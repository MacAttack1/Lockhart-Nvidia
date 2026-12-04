// record.h - stage 2: the game's GPU work recorded into the PC command list.
// Included inside d3d12.cpp's anonymous namespace after translated_host.h (it needs res_real,
// real_cpu_handle, pc_gpu_address, the heap table and translated_pipeline()).
//
// Until now the game's draws, dispatches, clears, copies and barriers were counted and dropped.
// Here they are put on the PC list the game's list stands for, in the game's order:
//   * State the PC list keeps (topology, viewports, scissors, blend factor, stencil reference,
//     vertex/index buffers, render targets) is set as the game sets it, with addresses and
//     descriptor handles translated.
//   * A draw or dispatch with a pipeline from VIctory's translations sets that pipeline, its host
//     root signature (translated_host.h), the descriptor heaps, the user data each stage reads
//     and its root views (VIctory draw.rs user_value / host_word: a table is its byte offset in
//     its heap, a constant its value, a root address the view's title address). Pipelines that
//     are stand-ins (no translation, refused by the driver) are not drawn.
//   * Root views whose title address has no PC resource read a zero-filled dummy buffer instead
//     of address 0 (a root view is not bounds-checked: address 0 is a GPU page fault).
//   * Resource states, VIctory's way (it ignores the title's layouts and keeps host textures in
//     COMMON): non-depth, single-sample textures that are render targets or UAVs are created
//     with simultaneous access (host_texture_desc), so they are promoted from COMMON to any use
//     and decay back after each submission. Depth and multisampled textures cannot be: Lockhart
//     moves them to the state a binding, clear or copy needs and back to COMMON when that ends
//     (and at Close). The title's own barriers become sync points: a UAV barrier for any barrier
//     that involves writing (VIctory list.rs pack_barrier_groups / global_barrier_needs_host).
// Kept out for now (counted, logged): ExecuteIndirect, DispatchX, CopyTextureRegionX,
// CopyResourceX, ResolveSubresource, UAV clears whose CPU handle is in a shader-visible heap,
// queries. LH_DRAW=0 turns recording off (the stage-1 behaviour).

// PC command list -> its ListState (dispatchLog), for GPU hang reports.
SRWLOCK g_listByPcLock = SRWLOCK_INIT;
std::unordered_map<const void*, ListState*> g_listByPc;
bool recording_on() {
    static const bool on = [] {
        char v[8] = {};
        bool off = GetEnvironmentVariableA("LH_DRAW", v, sizeof(v)) && v[0] == '0';
        lh::log("record: the game's GPU work %s (LH_DRAW=0 turns it off)", off ? "is NOT recorded" : "is recorded on the PC lists");
        return !off;
    }();
    return on;
}

// ---- counters (whole run) and their report ------------------------------------------------
enum RecCounter {
    kDraws, kDispatches, kMeshes, kClears, kCopies, kBarriers,
    kSkipNoPipeline, kSkipStandIn, kSkipRectangles, kSkipWrongKind, kSkipTopology, kSkipIndexBuffer, kSkipIndirect, kSkipDispatchX,
    kSkipCopyX, kSkipResolve, kSkipUavClear, kSkipCopyMismatch, kDummyRootView, kTableOutside, kMirrored, kTablesMoved, kFoldClash, kCbvMade, kCbvCopied, kCbvUnreadable, kCbvOverrun, kRootCbvUnaligned, kTablesExtended, kRecCounters
};
const char* kRecNames[kRecCounters] = {
    "draws", "dispatches", "mesh dispatches", "clears", "copies", "barrier sync points",
    "skipped: no pipeline set", "skipped: pipeline without a translation (stand-in or untranslated)",
    "skipped: rectangles with a pipeline lacking the rectangle geometry stage", "skipped: pipeline of the other kind", "skipped: topology PC lacks",
    "skipped: index buffer not found", "skipped: ExecuteIndirect", "skipped: DispatchX", "skipped: CopyTextureRegionX/CopyResourceX",
    "skipped: ResolveSubresource", "skipped: UAV clear (shader-visible CPU handle)", "skipped: CopyResource of unlike resources",
    "root views read the dummy buffer", "tables outside the bound heaps",
    "descriptors copied into the PC heap", "tables moved below the PC heap's end", "moved tables landing on used pages",
    "table constant buffers made over the ring", "table constant buffers copied at submission",
    "table constant buffers unreadable (zeroed)", "table constant buffers that lost their ring place",
    "root constant buffers not on 256 bytes (PC asks for 256)", "tables read past their declared size"};
volatile LONG64 g_rec[kRecCounters];
void rec(RecCounter c, LONG64 n = 1) { InterlockedAdd64(&g_rec[c], n); }
volatile LONG g_census = 0;  // census(): draws left to describe
thread_local uint32_t t_lastTable[2];  // table_value: the last table's declared size and the size mirrored (census)
void record_report(LONG64 presents) {
    if (!recording_on()) return;
    if (presents < 0) {
        presents = -presents;  // census_on_change: the counters only
    } else {
        if (presents == 600) InterlockedExchange(&g_census, 60);   // the next 60 draws, dispatches and clears in detail
        if (presents == 3000) InterlockedExchange(&g_census, 40);  // and once more later, past start-up
    }
    char line[1600];
    int o = snprintf(line, sizeof(line), "record (after %lld frames):", (long long)presents);
    for (int i = 0; i < kRecCounters && o < (int)sizeof(line) - 80; i++) {
        LONG64 v = g_rec[i];
        if (v) o += snprintf(line + o, sizeof(line) - o, " %s %lld;", kRecNames[i], (long long)v);
    }
    lh::log("%s", line);
    lh::log("record: game textures - %ld registered for upload, %ld without a console layout; named by lists at submission %lld; "
            "uploaded %lld (%lld MB); unreadable %lld; disagreeing %lld; skipped as GPU-written %lld; still all zero %lld; "
            "not checked (unchanged lately) %lld",
            (long)g_texRegistered, (long)g_texRefused, (long long)g_texNamed, (long long)g_texUploads,
            (long long)(g_texUploadBytes >> 20), (long long)g_texUnreadable, (long long)g_texMismatch, (long long)g_texSkippedGpu,
            (long long)g_texZero, (long long)g_texResting);
    lh::log("record: descriptor tags read - found %lld, empty (zero) %lld, other bytes %lld, stale %lld, unreadable %lld; records %ld",
            (long long)g_tagStats[0], (long long)g_tagStats[1], (long long)g_tagStats[4], (long long)g_tagStats[2],
            (long long)g_tagStats[3], (long)g_recCount);
    lh::log("record: buffers in the game's memory (in place) %ld, not in place %ld; %ld windows, %lld MB open; addresses served by "
            "windows %lld", (long)g_inPlaceBuffers, (long)g_inPlaceRefused, (long)g_windowCount, (long long)(g_inPlaceBytes >> 20),
            (long long)g_windowAddresses);
    if (HeapData* big = g_bigViewHeap)
        lh::log("record: game view heap (%u descriptors, PC heap %u; pages of 4096) - written: %s | tables in: %s", big->gameCount,
                big->desc.NumDescriptors, page_ranges(g_pageWritten).c_str(), page_ranges(g_pageTabled).c_str());
}

// ---- census: a few frames' draws in detail (at the 600th frame) -----------------------------
const char* res_text(ID3D12Resource* r, char* buf, size_t n) {
    if (!r) return "none";
    D3D12_RESOURCE_DESC d = r->GetDesc();
    snprintf(buf, n, "%llux%u fmt %d", (unsigned long long)d.Width, d.Height, (int)d.Format);
    return buf;
}
// The render targets the census saw (frame 3000's window): sampled after the frame (d3d12.cpp
// Queue_PresentX), so the log tells which of them got anything drawn.
ID3D12Resource* volatile g_censusRt[8];
ID3D12Resource* census_rt(int i) { return i >= 0 && i < 8 ? g_censusRt[i] : nullptr; }
// present.h: the shown picture changed (another screen) - describe the next 40 draws, sample
// their render targets two frames on, and probe their tables again. At most 6 times a run.
volatile LONG64 g_censusSampleAt = -1;
void view_probe_rearm();  // view_probe.h
void census_on_change(LONG64 k) {
    static volatile LONG windows = 0;
    if (!recording_on() || InterlockedIncrement(&windows) > 6) return;
    lh::log("census: the picture changed at frame %lld - the next 40 commands in detail", (long long)k);
    record_report(-k);  // the counters as they stand (negative: not a regular report)
    for (int i = 0; i < 8; i++) g_censusRt[i] = nullptr;
    view_probe_rearm();
    InterlockedExchange64(&g_censusSampleAt, k + 2);
    InterlockedExchange(&g_census, 40);
}
LONG64 census_sample_at() { return g_censusSampleAt; }
bool census(ListState* s, const char* what, const char* extra) {
    if (g_census <= 0 || InterlockedDecrement(&g_census) < 0) return false;
    for (int i = 0; i < 8 && s->rt0; i++) {
        if (g_censusRt[i] == s->rt0) break;
        if (!g_censusRt[i] && InterlockedCompareExchangePointer((void* volatile*)&g_censusRt[i], s->rt0, nullptr) == nullptr) break;
    }
    const TranslatedPipeline* tp = s->pipeline ? translated_pipeline(s->pipeline) : nullptr;
    char a[64], b[64];
    lh::log("census: %s pso %p (%s%s) topo %u | %u RTs, rt0 %s %p%s, depth %s, viewport %.0f,%.0f %.0fx%.0f depth %.2f-%.2f, "
            "scissor %ld,%ld-%ld,%ld | %s", what, s->pipeline,
            tp ? "translated" : "not translated", tp && tp->rects ? ", rectangles" : "", s->topology, s->rtCount,
            res_text(s->rt0, a, sizeof(a)), (void*)s->rt0, s->rt0 && s->rt0 == g_presented ? " (the presented one)" : "",
            res_text(s->ds, b, sizeof(b)), s->vp0.TopLeftX, s->vp0.TopLeftY, s->vp0.Width, s->vp0.Height, s->vp0.MinDepth,
            s->vp0.MaxDepth, s->sc0.left, s->sc0.top, s->sc0.right, s->sc0.bottom, extra);
    return true;
}

// ---- shared helpers ------------------------------------------------------------------------
// Buffers for root views whose title address has no PC resource: one only ever read (stays
// zero) and one for UAVs (host fault/sample counters and unknown title UAVs write into it).
ID3D12Resource* make_dummy(bool writable) {
    {
        ID3D12Resource* r = nullptr;
        if (!g_pcDevice) return r;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 4u << 20;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HRESULT hr = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                         __uuidof(ID3D12Resource), (void**)&r);
        lh::log("record: %s dummy buffer for unknown root views (4 MB) -> 0x%08lX", writable ? "writable" : "read-only",
                (unsigned long)hr);
        return r;
    }
}
uint64_t dummy_address(bool writable) {
    static ID3D12Resource* r = make_dummy(false);
    static ID3D12Resource* w = make_dummy(true);
    ID3D12Resource* b = writable ? w : r;
    return b ? b->GetGPUVirtualAddress() : 0;
}
// 1-descriptor shader-visible heaps bound when the game set none of a kind (the host root
// signatures index heaps directly, which needs both bound).
ID3D12DescriptorHeap* make_fallback_heap(bool sampler) {
    ID3D12DescriptorHeap* h = nullptr;
    if (!g_pcDevice) return h;
    D3D12_DESCRIPTOR_HEAP_DESC d{};
    d.Type = sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    d.NumDescriptors = 1;
    d.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    HRESULT hr = g_pcDevice->CreateDescriptorHeap(&d, __uuidof(ID3D12DescriptorHeap), (void**)&h);
    lh::log("record: fallback %s heap -> 0x%08lX", sampler ? "sampler" : "view", (unsigned long)hr);
    return h;
}
ID3D12DescriptorHeap* fallback_heap(bool sampler) {
    static ID3D12DescriptorHeap* v = make_fallback_heap(false);
    static ID3D12DescriptorHeap* smp = make_fallback_heap(true);
    return sampler ? smp : v;
}

// RTV/DSV descriptor (real CPU handle) -> the resource it views, to know what a binding uses.
SRWLOCK g_viewResLock = SRWLOCK_INIT;
std::map<uint64_t, ID3D12Resource*>* g_viewRes;
void note_view_resource(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* r) {
    AcquireSRWLockExclusive(&g_viewResLock);
    if (!g_viewRes) g_viewRes = new std::map<uint64_t, ID3D12Resource*>;
    (*g_viewRes)[h.ptr] = r;
    ReleaseSRWLockExclusive(&g_viewResLock);
}
ID3D12Resource* view_resource(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ID3D12Resource* r = nullptr;
    AcquireSRWLockShared(&g_viewResLock);
    if (g_viewRes) {
        auto it = g_viewRes->find(h.ptr);
        if (it != g_viewRes->end()) r = it->second;
    }
    ReleaseSRWLockShared(&g_viewResLock);
    return r;
}

// Resources about to be released (retire_tick): no record, render target view or census sample
// may name them afterwards.
void forget_resources(const std::unordered_set<ID3D12Resource*>& gone) {
    // Views of them become null views - in the record, in the PC heap slot it was first copied to
    // (if the game's descriptor there still is that view) and in every table slot that shows it
    // (the made caches). A view the game still names then reads zeros instead of freed memory
    // (a texture let go because its memory held another one may still sit in a table).
    std::unordered_set<uint32_t> views;
    for (UINT i = 0; i < kRecords; i++)
        if (g_recRes[i] && gone.count(g_recRes[i])) {
            g_recRes[i] = nullptr;
            g_recTex[i] = nullptr;
            views.insert(i);
            if (g_recRebuildOk[i]) InterlockedExchange(&g_recEvicted[i], 1);  // made again when a table names it
        }
    if (!views.empty() && g_pcDevice) {
        D3D12_SHADER_RESOURCE_VIEW_DESC n{};
        n.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        n.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        n.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        n.Texture2D.MipLevels = 1;
        for (uint32_t r : views) {
            const D3D12_CPU_DESCRIPTOR_HANDLE rec{(SIZE_T)(g_recCpu + (uint64_t)r * g_recInc)};
            g_pcDevice->CreateShaderResourceView(nullptr, &n, rec);
            uint32_t gen = 0;
            if (g_recSlot[r] && g_recGame[r] && peek_tag(g_recGame[r]) && read_tag(g_recGame[r], &gen) == r)
                g_pcDevice->CopyDescriptorsSimple(1, {(SIZE_T)g_recSlot[r]}, rec, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        AcquireSRWLockShared(&g_heapTableLock);
        for (auto& kv : g_heapsByCpu) {
            HeapData* h = kv.second;
            if (!h->made) continue;
            for (uint64_t p = 0; p < h->desc.NumDescriptors; p++) {
                const uint64_t k = h->made[p];
                if (!k || !views.count((uint32_t)k)) continue;
                g_pcDevice->CopyDescriptorsSimple(1, {(SIZE_T)(h->realCpuStart + p * h->increment)},
                                                  {(SIZE_T)(g_recCpu + (uint64_t)(uint32_t)k * g_recInc)},
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                h->made[p] = 0;  // copied again (and the record made again first) when a table names it
            }
        }
        ReleaseSRWLockShared(&g_heapTableLock);
    }
    for (int i = 0; i < 8; i++)
        if (ID3D12Resource* c = g_censusRt[i]; c && gone.count(c)) g_censusRt[i] = nullptr;
    AcquireSRWLockExclusive(&g_viewResLock);
    if (g_viewRes)
        for (auto it = g_viewRes->begin(); it != g_viewRes->end();) {
            if (gone.count(it->second)) it = g_viewRes->erase(it);
            else ++it;
        }
    ReleaseSRWLockExclusive(&g_viewResLock);
}
void copy_view_resource(D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from) {
    note_view_resource(to, view_resource(from));
}

// Textures Lockhart moves between states itself: those without simultaneous access.
bool tracked(ID3D12Resource* r) {
    if (!r) return false;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    return d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
}
UINT tracked_state(ListState* s, ID3D12Resource* r) {
    for (auto& t : s->states)
        if (t.first == r) return t.second;
    return D3D12_RESOURCE_STATE_COMMON;
}
void move_to(ListState* s, ID3D12GraphicsCommandList* L, ID3D12Resource* r, UINT want) {
    if (!tracked(r)) return;
    UINT have = tracked_state(s, r);
    if (have == want) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = (D3D12_RESOURCE_STATES)have;
    b.Transition.StateAfter = (D3D12_RESOURCE_STATES)want;
    L->ResourceBarrier(1, &b);
    for (auto& t : s->states)
        if (t.first == r) {
            t.second = want;
            return;
        }
    s->states.push_back({r, want});
}
// Everything Lockhart moved back to COMMON except what `keep` lists.
void settle(ListState* s, ID3D12GraphicsCommandList* L, ID3D12Resource* const* keep = nullptr, size_t nkeep = 0) {
    for (auto& t : s->states) {
        if (t.second == D3D12_RESOURCE_STATE_COMMON) continue;
        bool kept = false;
        for (size_t i = 0; i < nkeep; i++) kept |= keep[i] == t.first;
        if (kept) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t.first;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = (D3D12_RESOURCE_STATES)t.second;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        L->ResourceBarrier(1, &b);
        t.second = D3D12_RESOURCE_STATE_COMMON;
    }
}
void sync_point(ID3D12GraphicsCommandList* L) {
    if (L->GetType() == D3D12_COMMAND_LIST_TYPE_COPY) return;  // copy queues run in order; no UAVs there
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = nullptr;
    L->ResourceBarrier(1, &b);
    rec(kBarriers);
}

ID3D12GraphicsCommandList* rl(void* self) { return data<ListData>(self)->real; }

// ---- state the PC list keeps -----------------------------------------------------------------
// The console's own list topologies (VIctory draw.rs): 6 triangle fan, 17 rectangles, 18 line
// loop, 19 quads, 20 quad strip. Rectangles draw as triangle lists through the pipeline's
// rectangle geometry stage (translated_host.h find_rect_gs); the others as triangle lists, as
// VIctory draws them. Resolved at each draw, since the pipeline decides for rectangles.
const uint32_t kRectangles = 17;
void WINAPI Rec_IASetPrimitiveTopology(void* self, UINT t) {
    ListState* s = list_state(self);
    const bool pc = t <= 5 || (t >= 10 && t <= 13) || (t >= 33 && t <= 64);
    const bool console = t == 6 || t == kRectangles || t == 18 || t == 19 || t == 20;
    s->topology = t;
    s->topologyOk = pc || console;
    if (!s->topologyOk) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8) lh::log("record: topology %u has no PC equivalent - draws skipped until another is set", t);
    } else if (console && t != kRectangles) {
        static volatile LONG seen[32];
        if (!InterlockedExchange(&seen[t], 1)) lh::log("record: console topology %u drawn as a triangle list", t);
    }
}
// The PC topology for this draw; false: do not draw.
bool set_draw_topology(ListState* s, ID3D12GraphicsCommandList* L, const TranslatedPipeline* tp) {
    if (!s->topologyOk) { rec(kSkipTopology); return false; }
    uint32_t pc = s->topology;
    if (pc == kRectangles) {
        if (!tp->rects) { rec(kSkipRectangles); return false; }
        pc = 4;
    } else if (pc == 6 || pc == 18 || pc == 19 || pc == 20) {
        pc = 4;
    }
    if (pc != s->boundTopology) {
        L->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)pc);
        s->boundTopology = pc;
    }
    return true;
}
void WINAPI Rec_RSSetViewports(void* self, UINT n, const D3D12_VIEWPORT* v) {
    if (n && v) {
        list_state(self)->vpW = v[0].Width;
        list_state(self)->vpH = v[0].Height;
        list_state(self)->vp0 = v[0];
    }
    if (n && v) rl(self)->RSSetViewports(n > 16 ? 16 : n, v);
}
void WINAPI Rec_RSSetScissorRects(void* self, UINT n, const D3D12_RECT* r) {
    if (n && r) list_state(self)->sc0 = r[0];
    if (n && r) rl(self)->RSSetScissorRects(n > 16 ? 16 : n, r);
}
void WINAPI Rec_OMSetBlendFactor(void* self, const FLOAT* f) { rl(self)->OMSetBlendFactor(f); }
void WINAPI Rec_OMSetStencilRef(void* self, UINT r) { rl(self)->OMSetStencilRef(r); }

void WINAPI Rec_SetDescriptorHeaps(void* self, UINT n, void* const* heaps) {
    ListState* s = list_state(self);
    for (UINT i = 0; heaps && i < n && i < 4; i++) {
        if (!heaps[i] || !lh::is_probe(heaps[i]) || *(void***)heaps[i] != g_heapVt) continue;
        HeapData* h = heap_of(heaps[i]);
        if (!(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;
        if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) s->viewHeap = h;
        else if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) s->samplerHeap = h;
    }
}

void WINAPI Rec_IASetIndexBuffer(void* self, const D3D12_INDEX_BUFFER_VIEW* v) {
    ListState* s = list_state(self);
    if (!v) {
        rl(self)->IASetIndexBuffer(nullptr);
        s->indexOk = false;
        return;
    }
    D3D12_INDEX_BUFFER_VIEW pc = *v;
    pc.BufferLocation = pc_gpu_address(v->BufferLocation);
    s->indexOk = pc.BufferLocation != 0;
    if (!s->indexOk) pc.SizeInBytes = 0;
    rl(self)->IASetIndexBuffer(s->indexOk ? &pc : nullptr);
}
void WINAPI Rec_IASetVertexBuffers(void* self, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (!v || !n || start + n > 32) return;
    D3D12_VERTEX_BUFFER_VIEW pc[32];
    ListState* st = list_state(self);
    for (UINT i = 0; i < n; i++) {
        pc[i] = v[i];
        pc[i].BufferLocation = pc_gpu_address(v[i].BufferLocation);
        if (start + i < 4) {
            st->vb[start + i] = v[i];
            st->vbPc[start + i] = pc[i].BufferLocation;
        }
        if (!pc[i].BufferLocation) pc[i].SizeInBytes = 0;  // a null slot reads zero
    }
    rl(self)->IASetVertexBuffers(start, n, pc);
}

void WINAPI Rec_OMSetRenderTargets(void* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    ListState* s = list_state(self);
    ID3D12GraphicsCommandList* L = rl(self);
    if (n > 8) n = 8;
    D3D12_CPU_DESCRIPTOR_HANDLE pc[8];
    ID3D12Resource* used[9];
    size_t nused = 0;
    UINT inc = g_pcDevice ? g_pcDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : 0;
    for (UINT i = 0; i < n && rts; i++) {
        pc[i] = single ? D3D12_CPU_DESCRIPTOR_HANDLE{real_cpu_handle(rts[0].ptr).ptr + (SIZE_T)i * inc} : real_cpu_handle(rts[i].ptr);
        if (ID3D12Resource* r = view_resource(pc[i])) used[nused++] = r;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE d{};
    if (dsv) {
        d = real_cpu_handle(dsv->ptr);
        if (ID3D12Resource* r = view_resource(d)) used[nused++] = r;
    }
    s->rtCount = n;
    s->rt0 = n && rts ? view_resource(pc[0]) : nullptr;
    s->ds = dsv ? view_resource(d) : nullptr;
    settle(s, L, used, nused);  // what is no longer bound goes back to COMMON
    for (UINT i = 0; i < n && rts; i++)
        if (ID3D12Resource* r = view_resource(pc[i])) move_to(s, L, r, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (dsv)
        if (ID3D12Resource* r = view_resource(d)) move_to(s, L, r, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    L->OMSetRenderTargets(n, n ? pc : nullptr, FALSE, dsv ? &d : nullptr);
}

// ---- draws and dispatches ---------------------------------------------------------------------
uint32_t table_offset(ListState* s, uint64_t handle) {
    if (HeapData* big = g_bigViewHeap)
        if (big->gpuStart && handle - big->gpuStart < (uint64_t)big->gameCount * big->increment)
            note_desc_page(g_pageTabled, (handle - big->gpuStart) / big->increment);
    HeapData* heaps[2] = {s->viewHeap, s->samplerHeap};
    for (HeapData* h : heaps) {
        if (!h) continue;
        const uint64_t span = (uint64_t)h->desc.NumDescriptors * h->increment;
        // The game's GPU handles are the real heap's (Heap_GetGPUDescriptorHandleForHeapStart).
        if (h->gpuStart && handle - h->gpuStart < span) return (uint32_t)(handle - h->gpuStart);
    }
    if (handle) {
        rec(kTableOutside);
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8)
            lh::log("record: table 0x%llx outside the bound heaps (views 0x%llx +%llu, samplers 0x%llx +%llu)",
                    (unsigned long long)handle, (unsigned long long)(s->viewHeap ? s->viewHeap->gpuStart : 0),
                    (unsigned long long)(s->viewHeap ? (uint64_t)s->viewHeap->desc.NumDescriptors * s->viewHeap->increment : 0),
                    (unsigned long long)(s->samplerHeap ? s->samplerHeap->gpuStart : 0),
                    (unsigned long long)(s->samplerHeap ? (uint64_t)s->samplerHeap->desc.NumDescriptors * s->samplerHeap->increment : 0));
    }
    return 0;
}
// ---- descriptor tables into the game's heap memory (d3d12.cpp begin_record) ----------------
// The game fills the tables' descriptors by copying tagged bytes; each table a draw reads gets
// its descriptors copied from their records into the PC heap. The game's heap is larger than
// PC allows (1,245,184 descriptors; 1,000,000 on PC, the last of them the shaders' null slot).
// From the recorded runs: the game writes views only into descriptors 0..12287, and its tables
// point into 360,448..1,245,183, so 12,288..360,447 is never used. A table that would run past
// the PC heap is moved down by kFoldShift into that unused range (bases from 995,904 land in
// 95,904..345,184 plus the table), and the shaders are given the moved offset. Collisions with
// what the game uses there are counted (kFoldClash) - none expected from those runs.
constexpr uint64_t kFoldShift = 900000;
uint64_t* made_of(HeapData* h) {
    uint64_t* m = h->made;
    if (m) return m;
    m = (uint64_t*)VirtualAlloc(nullptr, (SIZE_T)h->desc.NumDescriptors * 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!m) return nullptr;
    if (InterlockedCompareExchangePointer((void* volatile*)&h->made, m, nullptr) != nullptr) {
        VirtualFree(m, 0, MEM_RELEASE);
        m = h->made;
    }
    return m;
}
// ---- constant buffers named by tables (VIctory draw.rs `tables`: "Tables holding a constant
// buffer are made afresh for the draw ... with the constant data copied to upload memory when
// the list is submitted: the host wants constant buffers 256-byte aligned, the console only 16").
// A table descriptor whose record is a constant buffer view (d3d12.cpp #17) becomes, in the PC
// heap, a view of a 256-byte aligned place in an upload ring; the list notes (game address, ring
// place, size) and run_cbv_copies copies the game's bytes there when the list is submitted, so
// the GPU reads what the game had written by then, as on the console.
// The PC heap is shared by every list, as the game's heap is: a table slot named again by a list
// recorded before the first one was submitted keeps its ring place (same record: same bytes
// copied by each list at its own submission), rather than pointing the first list elsewhere.
// The ring is 256 MB; a place is reused only after 256 MB more were taken (some 25+ frames at
// VIctory's ~9 MB of constants a frame in the city). A copy whose place was taken again in
// between is counted and logged (kCbvOverrun) - it would be a list kept that long unsubmitted.
constexpr uint64_t kCbvRing = 256ull << 20;
ID3D12Resource* g_cbvRing;
uint8_t* g_cbvRingCpu;
uint64_t g_cbvRingGpu;
volatile LONG64 g_cbvNext;   // ring bytes taken so far (positions are absolute; place = position % kCbvRing)
bool cbv_ring_ready() {
    static const bool ok = [] {
        if (!g_pcDevice) return false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kCbvRing;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         __uuidof(ID3D12Resource), (void**)&g_cbvRing);
        void* cpu = nullptr;
        if (SUCCEEDED(hr)) hr = g_cbvRing->Map(0, nullptr, &cpu);
        lh::log("record: constant buffer ring for tables (%llu MB, upload) -> 0x%08lX", (unsigned long long)(kCbvRing >> 20),
                (unsigned long)hr);
        if (FAILED(hr)) return false;
        g_cbvRingCpu = (uint8_t*)cpu;
        g_cbvRingGpu = g_cbvRing->GetGPUVirtualAddress();
        return true;
    }();
    return ok;
}
// `bytes` (a multiple of 256, at most 64 KB) of the ring, never across its end: the position.
uint64_t cbv_ring_take(uint32_t bytes) {
    for (;;) {
        const uint64_t cur = (uint64_t)g_cbvNext;
        const uint64_t place = cur % kCbvRing;
        const uint64_t start = place + bytes > kCbvRing ? cur + (kCbvRing - place) : cur;
        if ((uint64_t)InterlockedCompareExchange64(&g_cbvNext, (LONG64)(start + bytes), (LONG64)cur) == cur) return start;
    }
}
// Whether the ring place at `pos` (`bytes` long) has not been taken again since.
bool cbv_ring_still(uint64_t pos, uint32_t bytes) { return (uint64_t)g_cbvNext - pos + bytes <= kCbvRing; }
uint64_t* cbv_of(HeapData* h) {
    uint64_t* m = h->cbv;
    if (m) return m;
    m = (uint64_t*)VirtualAlloc(nullptr, (SIZE_T)h->desc.NumDescriptors * 16, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!m) return nullptr;
    if (InterlockedCompareExchangePointer((void* volatile*)&h->cbv, m, nullptr) != nullptr) {
        VirtualFree(m, 0, MEM_RELEASE);
        m = h->cbv;
    }
    return m;
}
// PC slot `p` of `h` becomes the constant buffer of record `r` for list `s`. One ring copy per
// record per recording of the list (the same constant buffer named by many tables is copied once).
void table_cbv(ListState* s, HeapData* h, uint64_t p, uint32_t r, uint64_t key) {
    uint64_t* c = cbv_of(h);
    if (!c || !cbv_ring_ready()) return;
    uint64_t* e = c + p * 2;
    const uint32_t size = g_recCbv[r];
    const uint32_t bytes = (size + 255) & ~255u;
    uint64_t pos;
    if (e[1] == key && e[0] && cbv_ring_still(e[0] - 1, bytes)) {
        pos = e[0] - 1;  // the slot's own place (see above: kept for lists not yet submitted)
    } else {
        auto it = s->cbvByKey.find(key);
        if (it != s->cbvByKey.end() && cbv_ring_still(it->second, bytes)) {
            pos = it->second;
        } else {
            pos = cbv_ring_take(bytes);
            rec(kCbvMade);
        }
        e[0] = pos + 1;
        e[1] = key;
    }
    // Written every time: other records may have been copied into the slot meanwhile.
    D3D12_CONSTANT_BUFFER_VIEW_DESC v{g_cbvRingGpu + pos % kCbvRing, bytes};
    g_pcDevice->CreateConstantBufferView(&v, {(SIZE_T)(h->realCpuStart + p * h->increment)});
    auto ins = s->cbvByKey.emplace(key, pos);
    if (!ins.second) {
        if (ins.first->second == pos) return;  // copied by this recording already
        ins.first->second = pos;
    }
    s->cbvCopies.push_back({g_recAddr[r], pos, size});
}
void mirror_table(ListState* s, HeapData* h, uint64_t base, uint64_t pcBase, uint32_t count) {
    uint64_t* made = made_of(h);
    if (!made) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t g = base + i, p = pcBase + i;
        if (g >= h->gameCount || p + 1 >= h->desc.NumDescriptors) break;
        uint32_t gen = 0;
        const uint32_t r = read_tag(h->cpuStart + g * h->increment, &gen);
        if (r == UINT32_MAX) continue;  // nothing tagged there (counted by read_tag)
        const uint64_t key = (uint64_t)gen << 32 | r;
        if (g_recCbv[r]) {  // a constant buffer: made for this list, every time (its bytes are copied at submission)
            table_cbv(s, h, p, r, key);
            host_tables_set(p, g_recStride[r], g_recAddr[r]);
            made[p] = 0;  // the slot shows the ring, not the record
            continue;
        }
        if (g_recEvicted[r] == 1 && rebuild_record(r)) made[p] = 0;  // its texture was let go: made again
        note_texture(s, g_recTex[r]);  // its contents, at submission (texture_upload.h)
        if (made[p] == key) continue;
        g_pcDevice->CopyDescriptorsSimple(1, {(SIZE_T)(h->realCpuStart + p * h->increment)},
                                          {(SIZE_T)(g_recCpu + (uint64_t)r * g_recInc)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        host_tables_set(p, g_recStride[r], g_recAddr[r]);
        made[p] = g_recEvicted[r] ? 0 : key;  // a null view for now: not cached, so the view goes in once it is made again
        rec(kMirrored);
    }
}
// Queue #10: before the lists go to the GPU, the constant buffers their tables name.
void run_cbv_copies(void* list) {
    ListState* s = data<ListData>(list)->state;
    if (!s || s->cbvCopies.empty() || !g_cbvRingCpu) return;
    for (const ListState::CbvCopy& c : s->cbvCopies) {
        uint8_t* dst = g_cbvRingCpu + c.pos % kCbvRing;
        if (!cbv_ring_still(c.pos, (c.size + 255) & ~255u)) {
            rec(kCbvOverrun);
            static volatile LONG n = 0;
            if (InterlockedIncrement(&n) <= 8)
                lh::log("record: a list's constant buffer copy (game 0x%llx, %u bytes) lost its ring place - the list waited "
                        "more than %llu MB of constants", (unsigned long long)c.src, c.size, (unsigned long long)(kCbvRing >> 20));
            continue;
        }
        if (!read_quiet(dst, c.src, c.size)) {  // texture_upload.h
            memset(dst, 0, c.size);
            rec(kCbvUnreadable);
        }
    }
    rec(kCbvCopied, (LONG64)s->cbvCopies.size());
}
// The user-data value of a descriptor table: its byte offset in the bound heap (VIctory).
uint32_t table_value(ListState* s, const TranslatedPipeline* tp, uint32_t slot, uint64_t handle) {
    t_lastTable[0] = t_lastTable[1] = 0;
    const uint32_t info = slot < tp->tables.size() ? tp->tables[slot] : 0;
    HeapData* h = s->viewHeap;
    if ((info >> 30) == 1 && h && h->memory && h->gpuStart && records_ready() &&
        handle - h->gpuStart < (uint64_t)h->gameCount * h->increment) {
        const uint64_t base = (handle - h->gpuStart) / h->increment;
        // The root signature's ranges give the table's size, but the console shaders read past
        // them: a table is just memory to them, and the translations index it by byte offset (the
        // frame's final draw declares one descriptor and reads three - a buffer, the image and its
        // constants; the view probe saw the other two empty). So the table runs on while the game's
        // descriptors after it hold current records, up to kTableReach more.
        constexpr uint32_t kTableReach = 16;
        const uint32_t declared = info & 0x3fffffff;
        uint32_t count = declared;
        while (count < declared + kTableReach && base + count < h->gameCount &&
               peek_tag(h->cpuStart + (base + count) * h->increment))
            count++;
        if (count != declared) rec(kTablesExtended);
        t_lastTable[0] = declared;
        t_lastTable[1] = count;
        note_desc_page(g_pageTabled, base);
        const uint64_t limit = h->desc.NumDescriptors - 1;  // the null slot
        uint64_t pcBase = base;
        if (base + count > limit) {
            pcBase = base >= kFoldShift ? base - kFoldShift : 0;
            rec(kTablesMoved);
            // What the game itself uses in the range moved into (written pages, tabled pages).
            for (uint64_t pg = pcBase / kDescPage; pg <= (pcBase + count) / kDescPage && pg < kDescPages; pg++)
                if (g_pageWritten[pg] || g_pageTabled[pg]) {
                    rec(kFoldClash);
                    break;
                }
        }
        if (pcBase + count > limit) rec(kTableOutside);
        mirror_table(s, h, base, pcBase, count);
        return (uint32_t)(pcBase * h->increment);
    }
    return table_offset(s, handle);
}

// VIctory draw.rs user_value / host_word, for what Lockhart can give today.
uint32_t user_word(ListState* s, const TranslatedPipeline* tp, const RootArgs& a, const lh::vsh::UserData& u) {
    using namespace lh::vsh;
    const uint32_t slot = u.slot < 64 ? u.slot : 63;
    switch (u.root) {
        case Constants: return u.dword < 64 ? a.constants[slot][u.dword] : 0;
        case Descriptor: return (uint32_t)(a.views[slot] >> (u.dword ? 32 : 0));
        case Table: return table_value(s, tp, slot, a.tables[slot]);
        case ImmediateSampler: case ResourceHeap: case SamplerHeap: return 0;
        default: {
            const uint32_t kind = u.root - OtherBase;
            if (kind == kUserRootAddress) return (uint32_t)a.views[slot];
            if (kind == kUserRootAddress + 1) return (uint32_t)(a.views[slot] >> 32);
            if (kind == kUserPixelMask) return 0xF;
            if (kind == kUserViewAddress || kind == kUserViewAddress + 1) {
                // The game address of the buffer view at descriptor `dword` of table `slot`.
                HeapData* h = s->viewHeap;
                const uint64_t handle = a.tables[slot];
                if (h && h->memory && h->gpuStart && handle - h->gpuStart < (uint64_t)h->gameCount * h->increment) {
                    const uint64_t g = (handle - h->gpuStart) / h->increment + u.dword;
                    uint32_t gen = 0;
                    const uint32_t r = g < h->gameCount ? read_tag(h->cpuStart + g * h->increment, &gen) : UINT32_MAX;
                    if (r != UINT32_MAX) return (uint32_t)(g_recAddr[r] >> (kind == kUserViewAddress ? 0 : 32));
                }
                return 0;
            }
            return 0;  // memory base, bias, dispatch threads: not given yet
        }
    }
}
// Census detail for one draw: what each stage is given - its user-data words (with where each
// comes from) and its root views (the game's address, the PC address it became, and the first
// bytes the game has there).
void census_detail(ListState* s, bool compute, ID3D12GraphicsCommandList* L = nullptr) {
    const TranslatedPipeline* tp = s->pipeline ? translated_pipeline(s->pipeline) : nullptr;
    if (!tp) return;
    const RootArgs& a = compute ? s->compute : s->graphics;
    if (!tp->state.empty()) lh::log("census:   pipeline: %s", tp->state.c_str());
    static const char* const kRoot[] = {"constants", "descriptor", "table", "imm-sampler", "res-heap", "smp-heap"};
    for (int i = 0; i < 4; i++) {
        const D3D12_VERTEX_BUFFER_VIEW& v = s->vb[i];
        if (!v.BufferLocation && !v.SizeInBytes) continue;
        lh::log("census:   vertex buffer %d: game 0x%llx -> PC 0x%llx, %u bytes, stride %u", i, (unsigned long long)v.BufferLocation,
                (unsigned long long)s->vbPc[i], v.SizeInBytes, v.StrideInBytes);
        for (UINT k = 0; k < 4 && v.StrideInBytes && v.StrideInBytes <= 64; k++) {  // the first vertices, as floats and hex
            uint32_t w[16] = {};
            const UINT n = v.StrideInBytes / 4;
            if (!v.BufferLocation || !safe_read_bytes(w, (const void*)(v.BufferLocation + (uint64_t)k * v.StrideInBytes), n * 4)) break;
            char line[400];
            size_t o = 0;
            for (UINT j = 0; j < n && o + 40 < sizeof(line); j++) {
                float fl;
                memcpy(&fl, &w[j], 4);
                o += (size_t)snprintf(line + o, sizeof(line) - o, " %g(%08x)", fl, w[j]);
            }
            lh::log("census:     vertex %u:%s", k, line);
        }
    }
    for (const StageBinding& b : tp->stages) {
        if (!b.shader) continue;
        lh::log("census:   stage %u: %u user-data dwords, %zu root views; DXIL %zu bytes", (unsigned)b.shader->stage, b.userDataDwords,
                b.views.size(), b.shader->dxil.size());
        {
            // The host program itself, once per program (first 24): hex, 64 bytes a line, for offline
            // disassembly (llvm-dis reads the DXIL part).
            static const void* dumped[24] = {};
            bool seen = false;
            int slot = -1;
            for (int k = 0; k < 24; k++) {
                if (dumped[k] == b.shader) seen = true;
                if (!dumped[k] && slot < 0) slot = k;
            }
            if (!seen && slot >= 0) {
                dumped[slot] = b.shader;
                const std::vector<uint8_t>& x = b.shader->dxil;
                lh::log("census:     program %p (stage %u, %zu bytes) begins", (const void*)b.shader, (unsigned)b.shader->stage, x.size());
                for (size_t o = 0; o < x.size(); o += 64) {
                    char line[140];
                    size_t w = 0;
                    for (size_t j = o; j < x.size() && j < o + 64; j++) w += (size_t)snprintf(line + w, sizeof(line) - w, "%02x", x[j]);
                    lh::log("census:     hex %06zx %s", o, line);
                }
            }
        }
        if (b.shader->stage == 4) {  // the vertex stage's inputs, from its DXIL input signature
            const auto* d = b.shader->dxil.data();
            const size_t n = b.shader->dxil.size();
            size_t isg = 0, len = 0;
            if (n >= 32 && memcmp(d, "DXBC", 4) == 0) {
                uint32_t parts = 0;
                memcpy(&parts, d + 28, 4);
                for (uint32_t k = 0; k < parts && 32 + 4 * k + 4 <= n; k++) {
                    uint32_t off = 0;
                    memcpy(&off, d + 32 + 4 * k, 4);
                    if (off + 8 <= n && memcmp(d + off, "ISG1", 4) == 0) {
                        uint32_t l = 0;
                        memcpy(&l, d + off + 4, 4);
                        isg = off + 8;
                        len = l;
                    }
                }
            }
            if (isg && len >= 8 && isg + len <= n) {
                uint32_t count = 0, first = 0;
                memcpy(&count, d + isg, 4);
                memcpy(&first, d + isg + 4, 4);
                std::string names;
                for (uint32_t k = 0; k < count && k < 16 && isg + first + 32 * (k + 1) <= isg + len; k++) {
                    uint32_t nameOff = 0, index = 0, sv = 0;
                    const uint8_t* e = d + isg + first + 32 * k;
                    memcpy(&nameOff, e + 4, 4);
                    memcpy(&index, e + 8, 4);
                    memcpy(&sv, e + 12, 4);
                    if (nameOff < len) names += std::string(" ") + (const char*)(d + isg + nameOff) + std::to_string(index) + (sv ? "(sv)" : "");
                }
                lh::log("census:     vertex inputs (%u):%s", count, names.c_str());
            }
        }
        for (const lh::vsh::UserData& u : b.shader->userData) {
            const uint32_t v = user_word(s, tp, a, u);
            char where[48];
            if (u.root < 6) snprintf(where, sizeof(where), "%s p%u d%u", kRoot[u.root], u.slot, u.dword);
            else snprintf(where, sizeof(where), "host 0x%x p%u d%u", u.root - lh::vsh::OtherBase, u.slot, u.dword);
            const uint64_t raw = u.slot < 64 ? (u.root == lh::vsh::Table ? a.tables[u.slot] : a.views[u.slot]) : 0;
            lh::log("census:     ud[%u] = 0x%08x  (%s; game handle/address 0x%llx)", u.index, v, where, (unsigned long long)raw);
            if (u.root == lh::vsh::Table)
                lh::log("census:       table: %u descriptors declared by the root signature, %u mirrored", t_lastTable[0], t_lastTable[1]);
            HeapData* h = s->viewHeap;
            if (u.root == lh::vsh::Table && h && h->gpuStart && raw - h->gpuStart < (uint64_t)h->gameCount * h->increment) {
                const uint64_t at = h->cpuStart + (raw - h->gpuStart);  // the game's descriptor bytes
                uint32_t d[8] = {};
                const bool ok = safe_read_bytes(d, (const void*)at, sizeof(d));
                lh::log("census:       table descriptor 0 %s: %08x %08x %08x %08x %08x %08x %08x %08x%s", ok ? "" : "(unreadable)", d[0],
                        d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[0] == 0x3156484C ? " (Lockhart record tag)" : "");
                // Up to 4 descriptors of the table: each record's view (stride word, game address, PC
                // address) and the first floats the game has at that address.
                uint32_t kinds[3] = {};  // view_probe: raw buffer 1, 2D texture 2, constant buffer 3
                for (int k = 0; k < 4; k++) {
                    uint32_t gen = 0;
                    const uint32_t r = read_tag(at + (uint64_t)k * h->increment, &gen);
                    if (r == UINT32_MAX) continue;
                    if (k < 3) {
                        if (g_recCbv[r]) kinds[k] = 3;
                        else if (g_recRes[r] && g_recRes[r]->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                                 g_recRes[r]->GetDesc().DepthOrArraySize == 1 && g_recRes[r]->GetDesc().SampleDesc.Count == 1)
                            kinds[k] = 2;
                        else if (g_recStride[r] == 1) kinds[k] = 1;
                    }
                    const uint64_t ga = g_recAddr[r];
                    float f[8] = {};
                    const bool fr = ga && safe_read_bytes(f, (const void*)ga, sizeof(f));
                    lh::log("census:       [%d] record %u: stride word 0x%08x, game address 0x%llx -> PC 0x%llx%s | game floats %s%g %g %g %g %g %g %g %g",
                            k, r, g_recStride[r], (unsigned long long)ga, (unsigned long long)(ga ? pc_gpu_address(ga) : 0),
                            g_recCbv[r] ? " (constant buffer)" : "", fr ? "" : "(unreadable) ", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
                    if (ID3D12Resource* tr = g_recRes[r]) {
                        char tb[64];
                        char td[200];
                        tex_describe(g_recTex[r], td, sizeof(td));
                        lh::log("census:         texture %p %s%s | %s", (void*)tr, res_text(tr, tb, sizeof(tb)),
                                tr == g_presented ? " (the presented one)" : "", td);
                        if (g_recTex[r]) tex_investigate(g_recTex[r]);
                    }
                    static volatile LONG cbvRows = 0;
                    if (g_recCbv[r] && InterlockedIncrement(&cbvRows) <= 24) {
                        // Its 16-byte rows (the first 24 such buffers; up to 32 rows each: the vertex
                        // stages read their matrices from rows such as 22-25).
                        lh::log("census:         constant buffer of %u bytes", g_recCbv[r]);
                        for (uint32_t row = 0; row < 32 && (row + 1) * 16 <= g_recCbv[r]; row++) {
                            float q[4] = {};
                            if (!safe_read_bytes(q, (const void*)(ga + row * 16), 16)) break;
                            lh::log("census:         row %2u: %g %g %g %g", row, q[0], q[1], q[2], q[3]);
                        }
                    }
                }
                // Ask the GPU what those slots give a shader (view_probe.h; logged after the frame).
                if (L && !compute) {
                    char what[160];
                    char rb[64];
                    snprintf(what, sizeof(what), "stage %u, table at PC index %u, rt0 %s%s", (unsigned)b.shader->stage, v >> 5,
                             res_text(s->rt0, rb, sizeof(rb)), s->rt0 && s->rt0 == g_presented ? " (the presented one)" : "");
                    view_probe(s, L, v >> 5, kinds, what);
                }
                // Descriptors 0-3 of the table that hold no tag: their bytes (a console descriptor
                // the game wrote itself would show here).
                for (int k = 0; k < 4; k++) {
                    uint32_t w[8] = {};
                    if (!safe_read_bytes(w, (const void*)(at + (uint64_t)k * h->increment), sizeof(w)) || w[0] == 0x3156484C) continue;
                    lh::log("census:       [%d] untagged: %08x %08x %08x %08x %08x %08x %08x %08x", k, w[0], w[1], w[2], w[3], w[4], w[5],
                            w[6], w[7]);
                }
            }
        }
        for (const StageBinding::View& v : b.views) {
            const uint64_t game = v.slot < 64 && !is_host_view(v.slot, v.kind == 2) ? a.views[v.slot] : 0;
            const uint64_t pc = game ? pc_gpu_address(game) : 0;
            uint32_t w[8] = {};
            const bool readable = game && safe_read_bytes(w, (const void*)game, sizeof(w));
            lh::log("census:     view p%u %s slot %u: game 0x%llx -> PC 0x%llx%s | game bytes %s %08x %08x %08x %08x %08x %08x %08x %08x",
                    v.param, v.kind == 0 ? "CBV" : v.kind == 1 ? "SRV" : "UAV", v.slot, (unsigned long long)game,
                    (unsigned long long)pc, is_host_view(v.slot, v.kind == 2) ? " (host's)" : "", readable ? "" : "(unreadable)",
                    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
}

// Sets pipeline, root signature, heaps, user data and root views. False: do not draw.
bool prepare(void* self, bool compute, bool mesh = false) {
    ListState* s = list_state(self);
    ID3D12GraphicsCommandList* L = rl(self);
    if (!s->pipeline) { rec(kSkipNoPipeline); return false; }
    const TranslatedPipeline* tp = translated_pipeline(s->pipeline);
    if (!tp) { rec(kSkipStandIn); return false; }
    if (tp->compute != compute) { rec(kSkipWrongKind); return false; }
    if (!compute && !mesh && !set_draw_topology(s, L, tp)) return false;
    auto* pso = (ID3D12PipelineState*)real_of(s->pipeline);
    if (!pso) { rec(kSkipStandIn); return false; }
    // Heaps first: with directly indexed heaps the root signature must be set after them.
    ID3D12DescriptorHeap* hs[2] = {s->viewHeap ? s->viewHeap->real : fallback_heap(false),
                                   s->samplerHeap ? s->samplerHeap->real : fallback_heap(true)};
    if (!hs[0] || !hs[1]) return false;
    bool heapsChanged = hs[0] != s->boundHeaps[0] || hs[1] != s->boundHeaps[1];
    if (heapsChanged) {
        L->SetDescriptorHeaps(2, hs);
        s->boundHeaps[0] = hs[0];
        s->boundHeaps[1] = hs[1];
    }
    if (pso != s->boundPso) {
        L->SetPipelineState(pso);
        s->boundPso = pso;
    }
    if (heapsChanged || s->boundRoot[compute] != tp->hostRoot) {
        if (compute) L->SetComputeRootSignature(tp->hostRoot);
        else L->SetGraphicsRootSignature(tp->hostRoot);
        s->boundRoot[compute] = tp->hostRoot;
    }
    const RootArgs& a = compute ? s->compute : s->graphics;
    for (const StageBinding& b : tp->stages) {
        if (b.userDataParam >= 0 && b.shader) {
            uint32_t ud[64] = {};
            const uint32_t n = b.userDataDwords < 64 ? b.userDataDwords : 64;
            for (const lh::vsh::UserData& u : b.shader->userData)
                if (u.index < n) ud[u.index] = user_word(s, tp, a, u);
            if (compute) L->SetComputeRoot32BitConstants((UINT)b.userDataParam, n, ud, 0);
            else L->SetGraphicsRoot32BitConstants((UINT)b.userDataParam, n, ud, 0);
        }
        for (const StageBinding::View& v : b.views) {
            uint64_t va = 0;
            if (is_host_view(v.slot, v.kind == 2)) {
                // The host's tables (d3d12.cpp host_tables_ready); the memory directory (t254) reads
                // the zero dummy - "no copy" for every page - and UAVs write the scratch dummy.
                if (v.kind == 1 && (v.slot == lh::vsh::kSlotStrides || v.slot == lh::vsh::kSlotTableStrides) && host_tables_ready())
                    va = g_strideBuf->GetGPUVirtualAddress();
                else if (v.kind == 1 && v.slot == lh::vsh::kSlotViewAddresses && host_tables_ready())
                    va = g_addrBuf->GetGPUVirtualAddress();
                else
                    va = dummy_address(v.kind == 2);
            } else if (v.slot < 64) {
                va = pc_gpu_address(a.views[v.slot]);
            }
            if (!va) {
                va = dummy_address(v.kind == 2);
                rec(kDummyRootView);
            }
            if (!va) return false;  // no dummy either: drawing would read address 0
            if (v.kind == 0 && va % 256) rec(kRootCbvUnaligned);
            if (compute) {
                if (v.kind == 0) L->SetComputeRootConstantBufferView(v.param, va);
                else if (v.kind == 1) L->SetComputeRootShaderResourceView(v.param, va);
                else L->SetComputeRootUnorderedAccessView(v.param, va);
            } else {
                if (v.kind == 0) L->SetGraphicsRootConstantBufferView(v.param, va);
                else if (v.kind == 1) L->SetGraphicsRootShaderResourceView(v.param, va);
                else L->SetGraphicsRootUnorderedAccessView(v.param, va);
            }
        }
    }
    return true;
}
// A GPU hang: what the hung program's first two descriptor tables (root parameters 0 and 1 -
// the hung compute programs read their buffers through them) showed: per slot the view's game
// address and size, the PC resource behind it and how that resource relates to the game's
// memory, and the first bytes the CPU sees there. A program reading counts from a buffer the
// GPU does not see as the game wrote it loops to its caps.
const char* window_kind(uint64_t at);  // d3d12.cpp
void describe_tables(const uint64_t* tables) {
    for (int t = 0; t < 2; t++) {
        const uint64_t handle = tables[t];
        if (!handle) continue;
        HeapData* h = nullptr;
        AcquireSRWLockShared(&g_heapTableLock);
        for (auto& kv : g_heapsByCpu)
            if (kv.second->gpuStart && handle - kv.second->gpuStart < (uint64_t)kv.second->gameCount * kv.second->increment) h = kv.second;
        ReleaseSRWLockShared(&g_heapTableLock);
        if (!h) {
            lh::log("      table %d: GPU handle 0x%llx is in no known heap", t, (unsigned long long)handle);
            continue;
        }
        const uint64_t first = (handle - h->gpuStart) / h->increment;
        lh::log("      table %d: heap slot %llu", t, (unsigned long long)first);
        for (uint64_t k = 0; k < 12 && first + k < h->gameCount; k++) {
            const uint64_t game = h->cpuStart + (first + k) * h->increment;
            uint32_t gen = 0;
            const uint32_t r = read_tag(game, &gen);
            if (r == UINT32_MAX) {
                lh::log("        +%llu: no record", (unsigned long long)k);
                continue;
            }
            const uint64_t at = g_recAddr[r];
            char res[160] = "no PC resource noted";
            if (ID3D12Resource* pr = g_recRes[r]) {
                const D3D12_RESOURCE_DESC d = pr->GetDesc();
                snprintf(res, sizeof(res), "PC resource dim %d %llux%u format %d", (int)d.Dimension, (unsigned long long)d.Width, d.Height,
                         (int)d.Format);
            }
            uint32_t w[8] = {};
            const bool readable = at && safe_read_bytes(w, (const void*)at, sizeof(w));
            lh::log("        +%llu: record %u, game 0x%llx%s, stride word 0x%x, cbv %u bytes; %s; %s; CPU sees %s%08x %08x %08x %08x "
                    "%08x %08x %08x %08x",
                    (unsigned long long)k, r, (unsigned long long)at, g_recEvicted[r] ? " (evicted)" : "", g_recStride[r], g_recCbv[r],
                    res, at ? window_kind(at) : "-", readable ? "" : "(unreadable) ", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
}
// Notes a draw or dispatch the PC list now holds, for describe_hung_op.
void log_op(void* self, ListState* s, char kind, uint32_t x, uint32_t y, uint32_t z, const char* note = nullptr) {
    if (s->dispatchLog.empty()) {
        AcquireSRWLockExclusive(&g_listByPcLock);
        g_listByPc[rl(self)] = s;
        ReleaseSRWLockExclusive(&g_listByPcLock);
    }
    const RootArgs& a = kind == 'D' ? s->compute : s->graphics;
    s->dispatchLog.push_back({note ? nullptr : s->pipeline, x, y, z, kind, note, {a.tables[0], a.tables[1]}});
}
void WINAPI Rec_DrawInstanced(void* self, UINT verts, UINT inst, UINT v0, UINT i0) {
    ListState* s = list_state(self);
    s->draws++;
    {
        char e[64];
        snprintf(e, sizeof(e), "DrawInstanced %u vertices x %u", verts, inst);
        if (census(s, "draw", e)) census_detail(s, false, rl(self));
    }
    if (!prepare(self, false)) return;
    rl(self)->DrawInstanced(verts, inst, v0, i0);
    rec(kDraws);
    log_op(self, s, 'V', verts, inst, 0);
}
void WINAPI Rec_DrawIndexedInstanced(void* self, UINT idx, UINT inst, UINT start, INT base, UINT i0) {
    ListState* s = list_state(self);
    s->draws++;
    {
        char e[64];
        snprintf(e, sizeof(e), "DrawIndexedInstanced %u indices x %u%s", idx, inst, s->indexOk ? "" : " (no index buffer)");
        if (census(s, "draw", e)) census_detail(s, false, rl(self));
    }
    if (!s->indexOk) { rec(kSkipIndexBuffer); return; }
    if (!prepare(self, false)) return;
    rl(self)->DrawIndexedInstanced(idx, inst, start, base, i0);
    rec(kDraws);
    log_op(self, s, 'I', idx, inst, 0);
}
void WINAPI Rec_Dispatch(void* self, UINT x, UINT y, UINT z) {
    list_state(self)->dispatches++;
    {
        char e[64];
        snprintf(e, sizeof(e), "Dispatch %ux%ux%u", x, y, z);
        census(list_state(self), "dispatch", e);
    }
    if (!x || !y || !z || !prepare(self, true)) return;
    rl(self)->Dispatch(x, y, z);
    rec(kDispatches);
    log_op(self, list_state(self), 'D', x, y, z);
}
// A GPU hang (report_removed): DRED says the PC list `pc` stopped at its operation of `kind`
// number `index` (counted from 0 among that kind). Which pipeline that was, with its shaders' file names.
void describe_hung_op(const void* pc, char kind, UINT index) {
    const char* what = kind == 'D' ? "dispatch" : kind == 'V' ? "draw" : "indexed draw";
    AcquireSRWLockShared(&g_listByPcLock);
    auto it = g_listByPc.find(pc);
    ListState* s = it == g_listByPc.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_listByPcLock);
    const ListState::DispatchRec* found = nullptr;
    UINT seen = 0, total = 0;
    if (s)
        for (const ListState::DispatchRec& d : s->dispatchLog) {
            if (d.kind != kind) continue;
            if (seen++ == index) found = &d;
            total++;
        }
    if (!found) {
        lh::log("    (%s #%u of this list: not one Lockhart recorded - %s)", what, index,
                s ? "the list has fewer" : "a list of Lockhart's own, or one it did not log");
        return;
    }
    const ListState::DispatchRec& d = *found;
    if (kind == 'D')
        lh::log("    that is dispatch #%u of %u in the list: %ux%ux%u groups, pipeline %p%s%s", index, total, d.x, d.y, d.z, d.pipeline,
                d.note ? " - " : "", d.note ? d.note : "");
    else
        lh::log("    that is %s #%u of %u in the list: %u %s x %u instances, pipeline %p", what, index, total, d.x,
                kind == 'V' ? "vertices" : "indices", d.y, d.pipeline);
    describe_tables(d.tables);
    const TranslatedPipeline* tp = d.pipeline ? translated_pipeline(d.pipeline) : nullptr;
    if (!tp) return;
    AcquireSRWLockShared(&g_txLock);
    for (const StageBinding& b : tp->stages) {
        const char* name = "(name not known)";
        if (g_txShaders)
            for (auto& kv : *g_txShaders)
                if (kv.second == b.shader) name = kv.first.c_str();
        lh::log("      stage %u shader: %s", b.shader ? b.shader->stage : 0u, name);
    }
    ReleaseSRWLockShared(&g_txLock);
}
void WINAPI Rec_DispatchMesh(void* self, UINT x, UINT y, UINT z) {
    ListState* s = list_state(self);
    s->dispatches++;
    if (!s->list6) rl(self)->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), (void**)&s->list6);
    if (!s->list6 || !x || !y || !z || !prepare(self, false, true)) return;
    s->list6->DispatchMesh(x, y, z);
    rec(kMeshes);
}
void WINAPI Rec_ExecuteIndirect(void* self) { list_state(self)->draws++; rec(kSkipIndirect); }
void WINAPI Rec_DispatchX(void* self) { list_state(self)->dispatches++; rec(kSkipDispatchX); }

// ---- clears -----------------------------------------------------------------------------------
void WINAPI Rec_ClearRenderTargetView(void* self, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT* color, UINT n, const D3D12_RECT* r) {
    ListState* s = list_state(self);
    ID3D12GraphicsCommandList* L = rl(self);
    s->clears++;
    D3D12_CPU_DESCRIPTOR_HANDLE h = real_cpu_handle(rtv.ptr);
    ID3D12Resource* res = view_resource(h);
    if (color) {
        char e[128], r[64];
        snprintf(e, sizeof(e), "ClearRenderTargetView %s to (%.3f %.3f %.3f %.3f)", res_text(res, r, sizeof(r)), color[0], color[1],
                 color[2], color[3]);
        census(s, "clear", e);
    }
    if (!res || !color) return;  // not a view Lockhart made: nothing known to clear
    // LH_DEBUG_PS=1: clears paint green, so a target that reaches the screen shows even when no
    // draw lands on it.
    static const bool green = [] {
        char v[8] = {};
        return GetEnvironmentVariableA("LH_DEBUG_PS", v, sizeof(v)) && (v[0] == '1' || v[0] == '2');
    }();
    static const FLOAT kGreen[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const UINT before = tracked_state(s, res);
    move_to(s, L, res, D3D12_RESOURCE_STATE_RENDER_TARGET);
    L->ClearRenderTargetView(h, green ? kGreen : color, n, n ? r : nullptr);
    move_to(s, L, res, before);
    rec(kClears);
}
void WINAPI Rec_ClearDepthStencilView(void* self, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
                                      UINT n, const D3D12_RECT* r) {
    ListState* s = list_state(self);
    ID3D12GraphicsCommandList* L = rl(self);
    s->clears++;
    D3D12_CPU_DESCRIPTOR_HANDLE h = real_cpu_handle(dsv.ptr);
    ID3D12Resource* res = view_resource(h);
    if (!res || !(flags & 3)) return;
    const UINT before = tracked_state(s, res);
    move_to(s, L, res, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    L->ClearDepthStencilView(h, (D3D12_CLEAR_FLAGS)(flags & 3), depth, stencil, n, n ? r : nullptr);
    move_to(s, L, res, before);
    rec(kClears);
}
bool in_shader_visible_heap(uint64_t realCpu) {
    bool visible = true;  // unknown: treat as unusable
    AcquireSRWLockShared(&g_heapTableLock);
    for (auto& e : g_heapsByCpu) {
        HeapData* d = e.second;
        if (realCpu - d->realCpuStart < (uint64_t)d->desc.NumDescriptors * d->increment) {
            visible = (d->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
            break;
        }
    }
    ReleaseSRWLockShared(&g_heapTableLock);
    return visible;
}
uint64_t pc_gpu_handle(ListState* s, uint64_t game) {
    HeapData* h = s->viewHeap;
    if (!h || !h->gpuStart) return 0;
    const uint64_t span = (uint64_t)h->desc.NumDescriptors * h->increment;
    return game - h->gpuStart < span ? game : 0;
}
template <bool Float>
void clear_uav(void* self, uint64_t gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu, void* res, const void* values, UINT n, const D3D12_RECT* r) {
    ListState* s = list_state(self);
    s->clears++;
    D3D12_CPU_DESCRIPTOR_HANDLE h = real_cpu_handle(cpu.ptr);
    ID3D12Resource* rr = res_real(res);
    uint64_t g = pc_gpu_handle(s, gpu);
    if (!rr || !values || !g || in_shader_visible_heap(h.ptr)) { rec(kSkipUavClear); return; }
    ID3D12GraphicsCommandList* L = rl(self);
    ID3D12DescriptorHeap* hs[2] = {s->viewHeap->real, s->samplerHeap ? s->samplerHeap->real : fallback_heap(true)};
    if (!hs[1]) { rec(kSkipUavClear); return; }
    if (hs[0] != s->boundHeaps[0] || hs[1] != s->boundHeaps[1]) {
        L->SetDescriptorHeaps(2, hs);
        s->boundHeaps[0] = hs[0];
        s->boundHeaps[1] = hs[1];
        s->boundRoot[0] = s->boundRoot[1] = nullptr;  // root signatures are set again after a heap change
    }
    if (Float) L->ClearUnorderedAccessViewFloat({g}, h, rr, (const FLOAT*)values, n, n ? r : nullptr);
    else L->ClearUnorderedAccessViewUint({g}, h, rr, (const UINT*)values, n, n ? r : nullptr);
    rec(kClears);
}
void WINAPI Rec_ClearUavUint(void* self, uint64_t gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu, void* res, const UINT* v, UINT n, const D3D12_RECT* r) {
    clear_uav<false>(self, gpu, cpu, res, v, n, r);
}
void WINAPI Rec_ClearUavFloat(void* self, uint64_t gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu, void* res, const FLOAT* v, UINT n, const D3D12_RECT* r) {
    clear_uav<true>(self, gpu, cpu, res, v, n, r);
}

// ---- copies -----------------------------------------------------------------------------------
void WINAPI Rec_CopyBufferRegion(void* self, void* dst, UINT64 dOff, void* src, UINT64 sOff, UINT64 n) {
    list_state(self)->copies++;
    if (!res_real(dst) || !res_real(src) || !n) return;
    // Piece by piece where a buffer is several runs of physical pages (segment_at); in one piece
    // otherwise (buffers in place at their window's offset).
    while (n) {
        uint64_t da = 0, dl = 0, sa = 0, sl = 0;
        ID3D12Resource* d = lh::is_probe(dst) ? segment_at(dst, dOff, &da, &dl) : nullptr;
        ID3D12Resource* s = lh::is_probe(src) ? segment_at(src, sOff, &sa, &sl) : nullptr;
        if (!d || !s) return;
        const UINT64 dw = d->GetDesc().Width, sw = s->GetDesc().Width;
        if (da > dw || sa > sw) return;  // PC rejects out-of-range copies
        UINT64 part = n;
        if (part > dl) part = dl;
        if (part > sl) part = sl;
        if (part > dw - da) part = dw - da;
        if (part > sw - sa) part = sw - sa;
        if (!part) return;
        rl(self)->CopyBufferRegion(d, da, s, sa, part);
        rec(kCopies);
        n -= part;
        dOff += part;
        sOff += part;
    }
}
void WINAPI Rec_CopyTextureRegion(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                  const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    ListState* s = list_state(self);
    s->copies++;
    if (!dst || !src) return;
    D3D12_TEXTURE_COPY_LOCATION d = *dst, c = *src;
    d.pResource = res_real(dst->pResource);
    c.pResource = res_real(src->pResource);
    if (!d.pResource || !c.pResource) return;
    // A footprint in a buffer in place starts at the buffer's offset in its window; PC wants
    // footprint offsets on 512 bytes.
    // A segmented buffer (segment_at): the run the footprint starts in.
    auto place = [](D3D12_TEXTURE_COPY_LOCATION& l, void* game) {
        if (l.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) return;
        if (lh::is_probe(game) && res_of(game)->segmented) {
            uint64_t off = 0, left = 0;
            if (ID3D12Resource* seg = segment_at(game, l.PlacedFootprint.Offset, &off, &left)) {
                l.pResource = seg;
                l.PlacedFootprint.Offset = off;
            }
        } else {
            l.PlacedFootprint.Offset += res_offset(game);
        }
    };
    place(d, dst->pResource);
    place(c, src->pResource);
    tex_gpu_written(d.pResource);  // its contents are the GPU's now, not the game's memory
    if ((d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && d.PlacedFootprint.Offset % 512) ||
        (c.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && c.PlacedFootprint.Offset % 512)) {
        rec(kSkipCopyMismatch);
        return;
    }
    // Footprints name the texture's format: Xbox-only ones become the PC format it was made with.
    if (d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        d.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)pc_format((UINT)d.PlacedFootprint.Footprint.Format);
    if (c.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        c.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)pc_format((UINT)c.PlacedFootprint.Footprint.Format);
    ID3D12GraphicsCommandList* L = rl(self);
    const UINT bd = tracked_state(s, d.pResource), bs = tracked_state(s, c.pResource);
    move_to(s, L, d.pResource, D3D12_RESOURCE_STATE_COPY_DEST);
    move_to(s, L, c.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE);
    L->CopyTextureRegion(&d, x, y, z, &c, box);
    move_to(s, L, d.pResource, bd);
    move_to(s, L, c.pResource, bs);
    rec(kCopies);
}
void WINAPI Rec_CopyResource(void* self, void* dst, void* src) {
    ListState* s = list_state(self);
    s->copies++;
    ID3D12Resource *d = res_real(dst), *c = res_real(src);
    if (!d || !c) return;
    D3D12_RESOURCE_DESC a = d->GetDesc(), b = c->GetDesc();
    if (a.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && b.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        // Buffers (possibly windows over the game's memory): the game buffers' own extents.
        const UINT64 n = res_of(dst)->desc.Width < res_of(src)->desc.Width ? res_of(dst)->desc.Width : res_of(src)->desc.Width;
        const UINT64 dOff = res_offset(dst), sOff = res_offset(src);
        if (dOff + n > a.Width || sOff + n > b.Width) {
            rec(kSkipCopyMismatch);
            return;
        }
        rl(self)->CopyBufferRegion(d, dOff, c, sOff, n);
        rec(kCopies);
        return;
    }
    if (a.Dimension != b.Dimension || a.Width != b.Width || a.Height != b.Height || a.DepthOrArraySize != b.DepthOrArraySize ||
        a.MipLevels != b.MipLevels || a.SampleDesc.Count != b.SampleDesc.Count ||
        (a.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && format_family((UINT)a.Format) != format_family((UINT)b.Format))) {
        rec(kSkipCopyMismatch);
        return;
    }
    tex_gpu_written(d);  // its contents are the GPU's now, not the game's memory
    ID3D12GraphicsCommandList* L = rl(self);
    const UINT bd = tracked_state(s, d), bs = tracked_state(s, c);
    move_to(s, L, d, D3D12_RESOURCE_STATE_COPY_DEST);
    move_to(s, L, c, D3D12_RESOURCE_STATE_COPY_SOURCE);
    L->CopyResource(d, c);
    move_to(s, L, d, bd);
    move_to(s, L, c, bs);
    rec(kCopies);
}
void WINAPI Rec_CopyX(void* self) { list_state(self)->copies++; rec(kSkipCopyX); }
void WINAPI Rec_Resolve(void* self) { list_state(self)->copies++; rec(kSkipResolve); }

// ---- barriers: the title's become sync points (states are Lockhart's own, see above) ---------
UINT WINAPI Rec_ResourceBarrier(void* self, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    list_state(self)->barriers++;
    // Every legacy barrier (transition, UAV, aliasing) orders work: one sync point for the call.
    if (b && n) sync_point(rl(self));
    return 0;
}
// #146 Barrier(groups): D3D12_BARRIER_GROUP {type, count, pointer}; every barrier starts
// {syncBefore, syncAfter, accessBefore, accessAfter}. A sync point where any side writes or is
// COMMON / NO_ACCESS (VIctory global_barrier_needs_host).
void WINAPI Rec_BarrierGroups(void* self, UINT n, const uint8_t* groups) {
    list_state(self)->barriers++;
    struct Group { uint32_t type, num; const uint8_t* p; };
    const uint32_t kWrite = 0x8 | 0x10 | 0x20 | 0x100 | 0x400 | 0x1000 | 0x8000, kNoAccess = 0x80000000u;
    // D3D12_BARRIER_TYPE 0 global (16 bytes), 1 texture (64), 2 buffer (40).
    const size_t stride[3] = {16, 64, 40};
    bool need = false;
    for (UINT g = 0; groups && g < n && g < 256 && !need; g++) {
        Group gr;
        memcpy(&gr, groups + g * sizeof(Group), sizeof(Group));
        if (gr.type > 2 || !gr.p) { need = true; break; }
        const size_t st = stride[gr.type];
        for (uint32_t i = 0; i < gr.num && i < 4096 && !need; i++) {
            uint32_t w[4];
            memcpy(w, gr.p + i * st, 16);
            if (!w[0] || !w[1]) continue;  // no work before or after: nothing to wait for
            need = !w[2] || !w[3] || w[2] == kNoAccess || w[3] == kNoAccess || ((w[2] | w[3]) & kWrite);
        }
    }
    if (need) sync_point(rl(self));
}

// ---- list life ------------------------------------------------------------------------------
HRESULT WINAPI Rec_Close(void* self) {
    ListState* s = list_state(self);
    settle(s, rl(self));
    s->states.clear();
    rl(self)->Close();
    return S_OK;
}

void install_record_methods(void** vt) {
    if (!recording_on()) return;
    vt[9] = (void*)&Rec_Close;
    vt[12] = (void*)&Rec_DrawInstanced;
    vt[13] = (void*)&Rec_DrawIndexedInstanced;
    vt[14] = (void*)&Rec_Dispatch;
    vt[15] = (void*)&Rec_CopyBufferRegion;
    vt[16] = (void*)&Rec_CopyTextureRegion;
    vt[17] = (void*)&Rec_CopyResource;
    vt[19] = (void*)&Rec_Resolve;
    vt[20] = (void*)&Rec_IASetPrimitiveTopology;
    vt[21] = (void*)&Rec_RSSetViewports;
    vt[22] = (void*)&Rec_RSSetScissorRects;
    vt[23] = (void*)&Rec_OMSetBlendFactor;
    vt[24] = (void*)&Rec_OMSetStencilRef;
    vt[26] = (void*)&Rec_ResourceBarrier;
    vt[32] = (void*)&Rec_SetDescriptorHeaps;
    vt[47] = (void*)&Rec_IASetIndexBuffer;
    vt[48] = (void*)&Rec_IASetVertexBuffers;
    vt[50] = (void*)&Rec_OMSetRenderTargets;
    vt[51] = (void*)&Rec_ClearDepthStencilView;
    vt[52] = (void*)&Rec_ClearRenderTargetView;
    vt[53] = (void*)&Rec_ClearUavUint;
    vt[54] = (void*)&Rec_ClearUavFloat;
    vt[61] = (void*)&Rec_ExecuteIndirect;
    vt[80] = (void*)&Rec_DispatchX;
    vt[85] = (void*)&Rec_CopyX;
    vt[86] = (void*)&Rec_CopyX;
    vt[100] = (void*)&Rec_DispatchX;  // DispatchMeshX: arguments not known yet
    vt[129] = (void*)&Rec_DispatchMesh;
    vt[146] = (void*)&Rec_BarrierGroups;
}
