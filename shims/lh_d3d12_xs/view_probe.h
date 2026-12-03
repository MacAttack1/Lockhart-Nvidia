// Included inside d3d12.cpp's anonymous namespace (after rect_gs_compile.h).
//
// Diagnostic: what a draw's shaders actually see through a descriptor table.
//
// The census (record.h) logs what Lockhart believes a table holds - the records and the game's
// bytes behind them. This asks the GPU instead: right after a census draw, a one-thread compute
// shader reads the same PC heap slots the draw's shaders index (raw buffer words, texture texels,
// constant buffer rows) and writes them to a CPU-readable buffer; the values are logged after the
// frame (view_probe_report, from Queue_PresentX). A slot that reads back zeros where the game's
// memory holds numbers is the descriptor that lost them.
//
// Up to kProbes probes per run, one per census draw that has a table. After a probe the list's
// compute pipeline and root signature are forgotten (record.h prepare sets them again).
constexpr int kProbes = 8;
constexpr int kProbeDwords = 64;  // per probe: 3 slots x 20 dwords, then a marker
struct ProbeSlotKind { uint32_t kind; };  // 0 nothing, 1 raw buffer, 2 2D texture, 3 constant buffer
ID3D12Resource* g_probeOut;
uint32_t* g_probeCpu;
ID3D12RootSignature* g_probeRoot;
ID3D12PipelineState* g_probePso;
volatile LONG g_probeCount = 0;
char g_probeWhat[kProbes][160];
uint32_t g_probeKinds[kProbes][3];

bool probe_ready() {
    static const bool ok = [] {
        if (!g_pcDevice) return false;
        std::string why;
        const std::string hlsl =
            "cbuffer P : register(b0) { uint first; uint kinds; uint slot; uint pad; };\n"
            "RWByteAddressBuffer o : register(u0);\n"
            "struct Rows { float4 v[32]; };\n"
            "[numthreads(1, 1, 1)] void main() {\n"
            "    uint base = slot * 256;\n"
            "    for (uint k = 0; k < 3; k++) {\n"
            "        uint kind = (kinds >> (k * 4)) & 15;\n"
            "        uint at = base + k * 80;\n"
            "        if (kind == 1) {\n"
            "            ByteAddressBuffer r = ResourceDescriptorHeap[first + k];\n"
            "            for (uint i = 0; i < 20; i++) o.Store(at + i * 4, r.Load(i * 4));\n"
            "        } else if (kind == 2) {\n"
            "            Texture2D<float4> t = ResourceDescriptorHeap[first + k];\n"
            "            uint w, h;\n"
            "            t.GetDimensions(w, h);\n"
            "            o.Store2(at, uint2(w, h));\n"
            "            o.Store4(at + 8, asuint(t.Load(int3(w / 2, h / 2, 0))));\n"
            "            o.Store4(at + 24, asuint(t.Load(int3(w / 4, h / 4, 0))));\n"
            "            o.Store4(at + 40, asuint(t.Load(int3(3 * w / 4, h / 2, 0))));\n"
            "        } else if (kind == 3) {\n"
            "            ConstantBuffer<Rows> c = ResourceDescriptorHeap[first + k];\n"
            "            o.Store4(at, asuint(c.v[0]));\n"
            "            o.Store4(at + 16, asuint(c.v[22]));\n"
            "            o.Store4(at + 32, asuint(c.v[23]));\n"
            "            o.Store4(at + 48, asuint(c.v[24]));\n"
            "            o.Store4(at + 64, asuint(c.v[25]));\n"
            "        }\n"
            "    }\n"
            "    o.Store(base + 252, 0xC0FFEEu);\n"
            "}\n";
        const std::vector<uint8_t> cs = rect_compile(hlsl, 6, &why, "cs");
        if (cs.empty()) {
            lh::log("view probe: compute shader not compiled: %s", why.c_str());
            return false;
        }
        D3D12_ROOT_PARAMETER1 p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, 4};
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = 2;
        rd.Desc_1_1.pParameters = p;
        rd.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        typedef HRESULT(WINAPI * SerFn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
        static auto ser = (SerFn)GetProcAddress(pc_d3d12(), "D3D12SerializeVersionedRootSignature");
        ID3DBlob *blob = nullptr, *err = nullptr;
        if (!ser || FAILED(ser(&rd, &blob, &err))) {
            lh::log("view probe: root signature not serialized: %s", err ? (const char*)err->GetBufferPointer() : "no serializer");
            if (err) err->Release();
            return false;
        }
        HRESULT hr = g_pcDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                     (void**)&g_probeRoot);
        blob->Release();
        if (FAILED(hr)) {
            lh::log("view probe: CreateRootSignature 0x%08lX", (unsigned long)hr);
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_probeRoot;
        pd.CS = {cs.data(), cs.size()};
        hr = g_pcDevice->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_probePso);
        if (FAILED(hr)) {
            lh::log("view probe: CreateComputePipelineState 0x%08lX", (unsigned long)hr);
            return false;
        }
        // CPU-readable and GPU-writable: a custom heap in system memory (write-back, L0).
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_CUSTOM;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kProbes * 256;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 __uuidof(ID3D12Resource), (void**)&g_probeOut);
        if (SUCCEEDED(hr)) hr = g_probeOut->Map(0, nullptr, (void**)&g_probeCpu);
        if (FAILED(hr)) {
            lh::log("view probe: output buffer 0x%08lX", (unsigned long)hr);
            return false;
        }
        memset(g_probeCpu, 0, kProbes * 256);
        lh::log("view probe: ready");
        return true;
    }();
    return ok;
}

// record.h census_detail: the table at PC heap index `first`, its first three slots of kinds `k`.
void view_probe(ListState* s, ID3D12GraphicsCommandList* L, uint32_t first, const uint32_t k[3], const char* what) {
    if (!L || L->GetType() == D3D12_COMMAND_LIST_TYPE_COPY || !(k[0] | k[1] | k[2])) return;
    if (g_probeCount >= kProbes || !s->viewHeap || !s->viewHeap->real || !probe_ready()) return;
    const LONG slot = InterlockedIncrement(&g_probeCount) - 1;
    if (slot >= kProbes) return;
    snprintf(g_probeWhat[slot], sizeof(g_probeWhat[slot]), "%s", what);
    memcpy(g_probeKinds[slot], k, sizeof(g_probeKinds[slot]));
    // The heaps the draw will use (as prepare binds them).
    ID3D12DescriptorHeap* hs[2] = {s->viewHeap->real, s->samplerHeap ? s->samplerHeap->real : nullptr};
    L->SetDescriptorHeaps(hs[1] ? 2 : 1, hs);
    s->boundHeaps[0] = hs[0];
    s->boundHeaps[1] = hs[1];
    L->SetComputeRootSignature(g_probeRoot);
    L->SetPipelineState(g_probePso);
    const uint32_t c[4] = {first, k[0] | k[1] << 4 | k[2] << 8, (uint32_t)slot, 0};
    L->SetComputeRoot32BitConstants(0, 4, c, 0);
    L->SetComputeRootUnorderedAccessView(1, g_probeOut->GetGPUVirtualAddress());
    L->Dispatch(1, 1, 1);
    // prepare() sets the game's compute pipeline and root signature again; the graphics pipeline too.
    s->boundPso = nullptr;
    s->boundRoot[0] = s->boundRoot[1] = nullptr;
}

// Queue_PresentX: the probes recorded so far, once their lists have run (every submission is
// waited for, so by the next frame they have).
volatile LONG g_probeReported = 0;
// census_on_change: probe the next census draws too (reported again after them).
void view_probe_rearm() {
    if (g_probeCpu) memset(g_probeCpu, 0, kProbes * 256);
    InterlockedExchange(&g_probeCount, 0);
    InterlockedExchange(&g_probeReported, 0);
}
void view_probe_report() {
    if (g_probeReported || !g_probeCpu || g_probeCount <= 0) return;
    InterlockedExchange(&g_probeReported, 1);
    const int n = g_probeCount < kProbes ? (int)g_probeCount : kProbes;
    for (int i = 0; i < n; i++) {
        const uint32_t* o = g_probeCpu + i * kProbeDwords;
        lh::log("view probe %d (%s): %s", i, g_probeWhat[i], o[63] == 0xC0FFEE ? "ran" : "DID NOT RUN (no marker)");
        for (int k = 0; k < 3; k++) {
            const uint32_t* q = o + k * 20;
            const float* f = (const float*)q;
            switch (g_probeKinds[i][k]) {
                case 1:
                    lh::log("  [%d] raw buffer words: %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x"
                            " (floats %g %g %g / %g %g %g / %g %g %g / %g %g %g)",
                            k, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15],
                            f[0], f[1], f[2], f[4], f[5], f[6], f[8], f[9], f[10], f[12], f[13], f[14]);
                    break;
                case 2:
                    lh::log("  [%d] texture %ux%u: centre (%g %g %g %g), quarter (%g %g %g %g), right (%g %g %g %g)", k, q[0], q[1],
                            f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13]);
                    break;
                case 3:
                    lh::log("  [%d] constant buffer row 0 (%g %g %g %g), rows 22-25 (%g %g %g %g) (%g %g %g %g) (%g %g %g %g) (%g %g %g %g)",
                            k, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16],
                            f[17], f[18], f[19]);
                    break;
                default:
                    break;
            }
        }
    }
}
