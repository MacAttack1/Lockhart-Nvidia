// command_list.h - the Xbox command list (ID3D12GraphicsCommandList, console layout).
// Included inside d3d12.cpp's anonymous namespace after ListData, data<>() and real_of().
//
// Slot map: the console's "newer" list layout the game uses, taken from VIctory
// (crates/victory-gpu/src/list.rs METHODS/MORE_METHODS/NEWER_METHODS with newer_slot(): every
// slot from 59 on is two later than on the 2020-era layout). Offsets are vtable byte offsets.
//
// Stage 1 (this file): the game can record and submit frames.
//   * Root arguments, the pipeline and root signatures are recorded per list (for the draw-time
//     binding of translated shaders, the next stage).
//   * Bottom-of-pipe value writes (#71/#72) and memory copies (#62) are kept in order and done
//     when the list is submitted: the game polls such values to know a frame is done.
//   * AllocateFromCommandAllocatorX (#148) hands out CPU memory, released at the list's Reset.
//   * Draws, dispatches, copies of resources, clears and barriers are counted, not yet recorded
//     into the PC list (they need the translated shaders' inputs to mean anything).
// shortcut: memory waits (#73/#74) are not waited for; the GPU does no title work yet.

struct DeferredOp {
    uint8_t kind;   // 0 value write, 1 memory copy, 2 GPU timestamp, 3 system timestamp
    uint8_t bytes;  // 4 or 8 for writes
    uint64_t dst, src_or_value, len;
};

struct HeapData;

struct RootArgs {
    uint64_t tables[64];      // GPU descriptor handles
    uint64_t views[64];       // GPU virtual addresses (CBV/SRV/UAV root views)
    uint32_t constants[64][64];
};

struct ListState {
    D3D12_VIEWPORT vp0{};   // first viewport and scissor (census)
    D3D12_RECT sc0{};
    D3D12_VERTEX_BUFFER_VIEW vb[4]{};  // the game's first vertex buffers (census)
    uint64_t vbPc[4]{};
    void* pipeline = nullptr;
    void* graphicsRoot = nullptr;
    void* computeRoot = nullptr;
    RootArgs graphics{}, compute{};
    std::vector<DeferredOp> ops;
    // record.h: the constant buffers this list's tables name, copied at submission (run_cbv_copies).
    struct CbvCopy {
        uint64_t src;  // game address
        uint64_t pos;  // ring position (absolute) of the copy
        uint32_t size;
    };
    std::vector<CbvCopy> cbvCopies;
    std::unordered_map<uint64_t, uint64_t> cbvByKey;  // record key -> ring position, this recording
    std::unordered_set<void*> textures;  // texture_upload.h: the game textures this list's tables name
    // record.h: the draws and dispatches recorded on the PC list, in order - a GPU hang names the PC
    // list and how far it got (DRED), which says which of these ran too long (describe_hung_op).
    // kind: 'D' Dispatch, 'V' DrawInstanced, 'I' DrawIndexedInstanced; for draws x is the vertex or
    // index count and y the instances. note: set for Lockhart's own work (the FSR stand-in).
    struct DispatchRec { void* pipeline; uint32_t x, y, z; char kind; const char* note; uint64_t tables[2]; };
    std::vector<DispatchRec> dispatchLog;
    // AllocateFromCommandAllocatorX blocks (VirtualAlloc), bump-allocated, kept across resets.
    std::vector<std::pair<uint8_t*, size_t>> blocks;
    size_t block = 0, used = 0;
    uint64_t draws = 0, dispatches = 0, copies = 0, clears = 0, barriers = 0;
    // record.h: what the PC list has bound, and the textures Lockhart moved out of COMMON.
    HeapData* viewHeap = nullptr;
    HeapData* samplerHeap = nullptr;
    bool topologyOk = false, indexOk = false;
    uint32_t topology = 0, boundTopology = ~0u;  // the game's; the one set on the PC list
    void* boundPso = nullptr;
    void* boundRoot[2] = {};  // graphics, compute
    void* boundHeaps[2] = {};
    ID3D12GraphicsCommandList6* list6 = nullptr;
    std::vector<std::pair<ID3D12Resource*, UINT>> states;
    // record.h census: what the draws write to.
    ID3D12Resource *rt0 = nullptr, *ds = nullptr;
    UINT rtCount = 0;
    float vpW = 0, vpH = 0;
    void forget_bindings() {
        viewHeap = samplerHeap = nullptr;
        topologyOk = indexOk = false;
        topology = 0;
        boundTopology = ~0u;
        boundPso = nullptr;
        boundRoot[0] = boundRoot[1] = nullptr;
        boundHeaps[0] = boundHeaps[1] = nullptr;
        states.clear();
    }
};

ListState* list_state(void* self) {
    ListData* d = data<ListData>(self);
    if (!d->state) d->state = new ListState;
    return d->state;
}

// --- recording ---------------------------------------------------------------------------

HRESULT list_reset_common(void* self, void* allocator) {
    ListState* s = list_state(self);
    s->ops.clear();
    s->cbvCopies.clear();
    s->cbvByKey.clear();
    s->textures.clear();
    s->dispatchLog.clear();
    s->pipeline = nullptr;
    s->forget_bindings();
    s->block = 0;
    s->used = 0;
    HRESULT hr = data<ListData>(self)->real->Reset((ID3D12CommandAllocator*)real_of(allocator), nullptr);
    if (FAILED(hr)) {
        // The PC list may still be open (the game resets lists it never closed): close and retry.
        data<ListData>(self)->real->Close();
        hr = data<ListData>(self)->real->Reset((ID3D12CommandAllocator*)real_of(allocator), nullptr);
    }
    if (FAILED(hr)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8) lh::log("command list Reset -> 0x%08lX", (unsigned long)hr);
    }
    return S_OK;
}

// #9 Close
HRESULT WINAPI List_Close(void* self) {
    HRESULT hr = data<ListData>(self)->real->Close();
    (void)hr;  // closing an already-closed list is harmless here
    return S_OK;
}
// #10 Reset(allocator, pipeline)
HRESULT WINAPI List_Reset(void* self, void* allocator, void* pso) {
    HRESULT hr = list_reset_common(self, allocator);
    list_state(self)->pipeline = pso;
    return hr;
}
// #139 ResetX(allocator, pipeline, flags) - the game asserts on failure
HRESULT WINAPI List_ResetX(void* self, void* allocator, void* pso, uint32_t) { return List_Reset(self, allocator, pso); }
// #8 GetType
UINT WINAPI List_GetType(void* self) { return (UINT)data<ListData>(self)->real->GetType(); }
// #11 ClearState(pipeline)
void WINAPI List_ClearState(void* self, void* pso) {
    ListState* s = list_state(self);
    s->pipeline = pso;
    s->graphicsRoot = s->computeRoot = nullptr;
    s->forget_bindings();  // record.h binds everything again at the next draw
}
// #25 SetPipelineState
void WINAPI List_SetPipelineState(void* self, void* pso) { list_state(self)->pipeline = pso; }
// #33/#34 Set{Compute,Graphics}RootSignature
void WINAPI List_SetComputeRootSignature(void* self, void* root) { list_state(self)->computeRoot = root; }
void WINAPI List_SetGraphicsRootSignature(void* self, void* root) { list_state(self)->graphicsRoot = root; }
// #35/#36 Set*RootDescriptorTable(index, GPU handle)
void WINAPI List_SetComputeRootTable(void* self, UINT i, uint64_t h) { if (i < 64) list_state(self)->compute.tables[i] = h; }
void WINAPI List_SetGraphicsRootTable(void* self, UINT i, uint64_t h) { if (i < 64) list_state(self)->graphics.tables[i] = h; }
// #37/#38 Set*Root32BitConstant(index, value, offset)
void WINAPI List_SetComputeRootConstant(void* self, UINT i, UINT v, UINT o) {
    if (i < 64 && o < 64) list_state(self)->compute.constants[i][o] = v;
}
void WINAPI List_SetGraphicsRootConstant(void* self, UINT i, UINT v, UINT o) {
    if (i < 64 && o < 64) list_state(self)->graphics.constants[i][o] = v;
}
// #39/#40 Set*Root32BitConstants(index, count, data, offset)
void set_constants(RootArgs& a, UINT i, UINT n, const void* src, UINT o) {
    if (i >= 64 || !src || o >= 64) return;
    if (n > 64 - o) n = 64 - o;
    memcpy(&a.constants[i][o], src, n * 4);
}
void WINAPI List_SetComputeRootConstants(void* self, UINT i, UINT n, const void* src, UINT o) { set_constants(list_state(self)->compute, i, n, src, o); }
void WINAPI List_SetGraphicsRootConstants(void* self, UINT i, UINT n, const void* src, UINT o) { set_constants(list_state(self)->graphics, i, n, src, o); }
// #41..#46 Set*Root{ConstantBuffer,ShaderResource,UnorderedAccess}View(index, address)
void WINAPI List_SetComputeRootView(void* self, UINT i, uint64_t va) { if (i < 64) list_state(self)->compute.views[i] = va; }
void WINAPI List_SetGraphicsRootView(void* self, UINT i, uint64_t va) { if (i < 64) list_state(self)->graphics.views[i] = va; }

// Counted for now (see the file comment).
void WINAPI List_Draw(void* self) { list_state(self)->draws++; }
void WINAPI List_Dispatch(void* self) { list_state(self)->dispatches++; }
void WINAPI List_Copy(void* self) { list_state(self)->copies++; }
void WINAPI List_Clear(void* self) { list_state(self)->clears++; }
void WINAPI List_Ignored(void*) {}
// #26 ResourceBarrier(count, barriers) -> 0 (the console returns a count; VIctory returns 0)
UINT WINAPI List_ResourceBarrier(void* self, UINT, const void*) {
    list_state(self)->barriers++;
    return 0;
}
// #146 Barrier(group count, groups) - enhanced barriers
void WINAPI List_BarrierGroups(void* self, UINT, const void*) { list_state(self)->barriers++; }
// #101 DriverHintX(feature, value) -> 0
uint64_t WINAPI List_DriverHint(void*, uint64_t, uint64_t) { return 0; }

// #71 Write32BitValueBottomOfPipeX(address, value, flush, flags)
void WINAPI List_Write32(void* self, uint64_t address, uint32_t value, uint32_t, uint32_t) {
    if (address) list_state(self)->ops.push_back({0, 4, address, value, 0});
}
// #72 Write64BitValueBottomOfPipeX(address, value, flush, flags): flags 1 GPU timestamp,
// 2 system timestamp, else the value.
void WINAPI List_Write64(void* self, uint64_t address, uint64_t value, uint32_t, uint32_t flags) {
    if (address) list_state(self)->ops.push_back({(uint8_t)(flags == 1 ? 2 : flags == 2 ? 3 : 0), 8, address, value, 0});
}
// #62 CopyMemoryToMemoryX(dst, src, length, flags): console GPU addresses are CPU addresses.
void WINAPI List_CopyMemory(void* self, uint64_t dst, uint64_t src, uint64_t len, uint32_t) {
    if (dst && src && len) list_state(self)->ops.push_back({1, 0, dst, src, len});
}

// #148 AllocateFromCommandAllocatorX(size, alignment) -> memory valid until the list's Reset.
void* WINAPI List_Allocate(void* self, uint64_t size, uint64_t alignment) {
    ListState* s = list_state(self);
    size_t align = alignment < 16 ? 16 : (size_t)alignment;
    if (align & (align - 1)) return nullptr;
    for (;;) {
        if (s->block < s->blocks.size()) {
            auto& b = s->blocks[s->block];
            size_t at = (s->used + align - 1) & ~(align - 1);
            if (at + size <= b.second) {
                s->used = at + size;
                return b.first + at;
            }
            s->block++;
            s->used = 0;
            continue;
        }
        size_t want = size + align > (1u << 20) ? (size_t)(size + align + 0xFFFF) & ~(size_t)0xFFFF : (1u << 20);
        auto* p = (uint8_t*)VirtualAlloc(nullptr, want, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) return nullptr;
        s->blocks.push_back({p, want});
    }
}

// --- submission ---------------------------------------------------------------------------

bool safe_write(uint64_t dst, const void* src, size_t n);
bool safe_copy(uint64_t dst, uint64_t src, size_t n);
bool mem_readable(uint64_t at, size_t n);  // texture_upload.h

void run_deferred(void* list) {
    ListState* s = data<ListData>(list)->state;
    if (!s) return;
    for (const DeferredOp& op : s->ops) {
        bool ok = true;
        if (op.kind == 1) {
            // Asked first, not faulted on: a fault goes through the crash logger (a minidump each).
            // A source with no memory behind it is a PC-only resource (a texture the GPU wrote):
            // its bytes are not in the game's memory, so there is nothing to copy here.
            ok = mem_readable(op.src_or_value, (size_t)op.len) && mem_readable(op.dst, (size_t)op.len) &&
                 safe_copy(op.dst, op.src_or_value, (size_t)op.len);
        } else {
            uint64_t v = op.src_or_value;
            if (op.kind >= 2) {
                LARGE_INTEGER t, f;
                QueryPerformanceCounter(&t);
                QueryPerformanceFrequency(&f);
                v = (uint64_t)t.QuadPart;
                if (op.kind == 2 && g_queueTsFreq)  // GPU ticks
                    v = (uint64_t)((double)t.QuadPart * (double)g_queueTsFreq / (double)f.QuadPart);
            }
            ok = safe_write(op.dst, &v, op.bytes);
        }
        if (!ok) {
            static volatile LONG n = 0;
            if (InterlockedIncrement(&n) <= 8)
                lh::log("command list: deferred %s at 0x%llx failed (no memory there)", op.kind == 1 ? "copy" : "write",
                        (unsigned long long)op.dst);
        }
    }
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 4)
        lh::log("command list submitted: %zu writes/copies done; recorded %llu draws, %llu dispatches, %llu copies, %llu "
                "clears, %llu barriers (not executed yet)",
                s->ops.size(), (unsigned long long)s->draws, (unsigned long long)s->dispatches, (unsigned long long)s->copies,
                (unsigned long long)s->clears, (unsigned long long)s->barriers);
}

void install_list_methods(void** vt) {
    vt[8] = (void*)&List_GetType;
    vt[9] = (void*)&List_Close;
    vt[10] = (void*)&List_Reset;
    vt[11] = (void*)&List_ClearState;
    vt[12] = (void*)&List_Draw;      // DrawInstanced
    vt[13] = (void*)&List_Draw;      // DrawIndexedInstanced
    vt[14] = (void*)&List_Dispatch;  // Dispatch
    vt[15] = (void*)&List_Copy;      // CopyBufferRegion
    vt[16] = (void*)&List_Copy;      // CopyTextureRegion
    vt[17] = (void*)&List_Copy;      // CopyResource
    vt[19] = (void*)&List_Copy;      // ResolveSubresource
    for (int i = 20; i <= 24; i++) vt[i] = (void*)&List_Ignored;  // topology, viewports, scissors, blend factor, stencil ref
    vt[25] = (void*)&List_SetPipelineState;
    vt[26] = (void*)&List_ResourceBarrier;
    vt[28] = (void*)&List_Ignored;  // BeginQuery
    vt[29] = (void*)&List_Ignored;  // EndQuery
    vt[30] = (void*)&List_Ignored;  // ResolveQueryData
    vt[32] = (void*)&List_Ignored;  // SetDescriptorHeaps
    vt[33] = (void*)&List_SetComputeRootSignature;
    vt[34] = (void*)&List_SetGraphicsRootSignature;
    vt[35] = (void*)&List_SetComputeRootTable;
    vt[36] = (void*)&List_SetGraphicsRootTable;
    vt[37] = (void*)&List_SetComputeRootConstant;
    vt[38] = (void*)&List_SetGraphicsRootConstant;
    vt[39] = (void*)&List_SetComputeRootConstants;
    vt[40] = (void*)&List_SetGraphicsRootConstants;
    vt[41] = vt[43] = vt[45] = (void*)&List_SetComputeRootView;   // CBV, SRV, UAV
    vt[42] = vt[44] = vt[46] = (void*)&List_SetGraphicsRootView;
    vt[47] = (void*)&List_Ignored;  // IASetIndexBuffer
    vt[48] = (void*)&List_Ignored;  // IASetVertexBuffers
    vt[50] = (void*)&List_Ignored;  // OMSetRenderTargets
    vt[51] = (void*)&List_Clear;    // ClearDepthStencilView
    vt[52] = (void*)&List_Clear;    // ClearRenderTargetView
    vt[53] = (void*)&List_Clear;    // ClearUnorderedAccessViewUint
    vt[54] = (void*)&List_Clear;    // ClearUnorderedAccessViewFloat
    vt[61] = (void*)&List_Draw;     // ExecuteIndirect (0x1e8)
    vt[62] = (void*)&List_CopyMemory;  // CopyMemoryToMemoryX (0x1f0)
    vt[70] = (void*)&List_Ignored;  // OMSetDepthBoundsX (0x230)
    vt[71] = (void*)&List_Write32;  // 0x238
    vt[72] = (void*)&List_Write64;  // 0x240
    vt[73] = (void*)&List_Ignored;  // Wait32BitValueX (0x248)
    vt[74] = (void*)&List_Ignored;  // Wait64BitValueX (0x250)
    vt[75] = (void*)&List_Ignored;  // SetPixelShaderDepthForceZOrderX (0x258)
    vt[80] = (void*)&List_Dispatch; // DispatchX (0x280)
    vt[85] = (void*)&List_Copy;     // CopyTextureRegionX (0x2a8)
    vt[86] = (void*)&List_Copy;     // CopyResourceX (0x2b0)
    vt[100] = (void*)&List_Dispatch;  // DispatchMeshX (0x320)
    vt[101] = (void*)&List_DriverHint;  // DriverHintX (0x328)
    vt[126] = (void*)&List_Ignored;   // RSSetShadingRate (0x3f0)
    vt[129] = (void*)&List_Dispatch;  // DispatchMesh (0x408)
    vt[131] = (void*)&List_Ignored;   // SyncTopOfPipeX (0x418)
    vt[132] = (void*)&List_Ignored;   // SyncBottomOfPipeX (0x420)
    vt[139] = (void*)&List_ResetX;    // 0x458
    vt[142] = (void*)&List_Ignored;   // OMSetSampleMaskX (0x470)
    vt[146] = (void*)&List_BarrierGroups;  // Barrier (0x490)
    vt[148] = (void*)&List_Allocate;  // AllocateFromCommandAllocatorX (0x4a0)
}
