// present_compose.h - several PresentX planes composed into one picture, as the console's display
// does. Included inside d3d12.cpp's anonymous namespace after rect_gs_compile.h (rect_compile).
//
// PresentX(planeCount, planes, ...): planes are D3D12XBOX_PRESENT_PLANE_PARAMETERS, 0x48 bytes
// apart; each { UINT64 token; UINT resourceCount @8; ID3D12Resource* const* resources @0x10;
// const RECT* sourceRect @0x18; ... } (xcl-dev/xcl hle/d3d12x/present.rs, PLANE_STRIDE and
// extract_planes). Plane 0 is the game's picture, drawn opaque; the planes after it (the UI)
// are drawn over it with premultiplied alpha (ONE, INV_SRC_ALPHA - xcl's compositor), each
// stretched over the whole window from its source rectangle. A game run as a Series S presents
// two planes - a 1080p scene and the UI - where it presented one before.

struct Compositor {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* opaque = nullptr;
    ID3D12PipelineState* blend = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D12DescriptorHeap* heap = nullptr;  // kMaxPlanes views for each of the presenter's 3 slots
    UINT inc = 0;
    bool broken = false;
};
constexpr UINT kMaxPlanes = 8;
Compositor g_compose;

bool compose_ready(DXGI_FORMAT target) {
    Compositor& c = g_compose;
    if (c.broken || !g_pcDevice) return false;
    if (c.opaque && c.format == target) return true;
    std::string why;
    std::vector<uint8_t> vs, ps;
    {
        const char* vsh =
            "struct C { float4 uv; uint index; };\n"
            "ConstantBuffer<C> c : register(b0);\n"
            "struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "O main(uint id : SV_VertexID) {\n"
            "    float2 p = float2((id << 1) & 2, id & 2);\n"
            "    O o;\n"
            "    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
            "    o.uv = lerp(c.uv.xy, c.uv.zw, p);\n"
            "    return o;\n"
            "}\n";
        const char* psh =
            "struct C { float4 uv; uint index; };\n"
            "ConstantBuffer<C> c : register(b0);\n"
            "SamplerState s : register(s0);\n"
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            "    Texture2D<float4> t = ResourceDescriptorHeap[c.index];\n"
            "    return t.SampleLevel(s, uv, 0);\n"
            "}\n";
        AcquireSRWLockExclusive(&g_rectLock);  // the compiler's objects are single-threaded
        vs = rect_compile(vsh, 6, &why, "vs");
        if (!vs.empty()) ps = rect_compile(psh, 6, &why, "ps");
        ReleaseSRWLockExclusive(&g_rectLock);
    }
    if (vs.empty() || ps.empty()) {
        lh::log("present: plane compositor not compiled (%s) - only plane 0 is shown", why.c_str());
        c.broken = true;
        return false;
    }
    if (!c.root) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {0, 0, 5};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC sd{};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd.MaxLOD = D3D12_FLOAT32_MAX;
        sd.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = 1;
        rd.Desc_1_1.pParameters = &p;
        rd.Desc_1_1.NumStaticSamplers = 1;
        rd.Desc_1_1.pStaticSamplers = &sd;
        rd.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        typedef HRESULT(WINAPI * SerFn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
        static auto ser = (SerFn)GetProcAddress(pc_d3d12(), "D3D12SerializeVersionedRootSignature");
        ID3DBlob *blob = nullptr, *err = nullptr;
        if (!ser || FAILED(ser(&rd, &blob, &err))) {
            lh::log("present: compositor root signature not serialized: %s", err ? (const char*)err->GetBufferPointer() : "no serializer");
            if (err) err->Release();
            c.broken = true;
            return false;
        }
        const HRESULT hr = g_pcDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                           __uuidof(ID3D12RootSignature), (void**)&c.root);
        blob->Release();
        if (FAILED(hr)) {
            lh::log("present: compositor CreateRootSignature 0x%08lX", (unsigned long)hr);
            c.broken = true;
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kMaxPlanes * 3;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_pcDevice->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&c.heap))) {
            lh::log("present: compositor descriptor heap failed");
            c.broken = true;
            return false;
        }
        c.inc = g_pcDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (c.opaque) c.opaque->Release();
    if (c.blend) c.blend->Release();
    c.opaque = c.blend = nullptr;
    for (int b = 0; b < 2; b++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = c.root;
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        pd.SampleMask = UINT_MAX;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = target;
        pd.SampleDesc.Count = 1;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = FALSE;
        D3D12_RENDER_TARGET_BLEND_DESC& rt = pd.BlendState.RenderTarget[0];
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        if (b) {
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D12_BLEND_ONE;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        const HRESULT hr = g_pcDevice->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                                   (void**)(b ? &c.blend : &c.opaque));
        if (FAILED(hr)) {
            lh::log("present: compositor pipeline (format %d) failed 0x%08lX", (int)target, (unsigned long)hr);
            c.broken = true;
            return false;
        }
    }
    c.format = target;
    lh::log("present: plane compositor ready (format %d)", (int)target);
    return true;
}

// Records into L: the planes drawn into bb (in RENDER_TARGET state) of w x h. uv[i] is plane i's
// source rectangle as fractions of its size. False: nothing recorded.
bool compose_record(ID3D12GraphicsCommandList* L, ID3D12Resource* bb, DXGI_FORMAT fmt, UINT w, UINT h,
                    ID3D12Resource* const* src, const float (*uv)[4], UINT n, UINT slot) {
    if (!compose_ready(fmt)) return false;
    Compositor& c = g_compose;
    static ID3D12DescriptorHeap* rtvHeap = [] {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 3;
        ID3D12DescriptorHeap* h = nullptr;
        g_pcDevice->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&h);
        return h;
    }();
    if (!rtvHeap) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += (SIZE_T)(slot % 3) * g_pcDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_pcDevice->CreateRenderTargetView(bb, nullptr, rtv);
    const UINT first = (slot % 3) * kMaxPlanes;
    for (UINT i = 0; i < n && i < kMaxPlanes; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = present_format(src[i]->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = c.heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)(first + i) * c.inc;
        g_pcDevice->CreateShaderResourceView(src[i], &v, h);
    }
    const FLOAT black[4] = {0, 0, 0, 1};
    L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    L->ClearRenderTargetView(rtv, black, 0, nullptr);
    D3D12_VIEWPORT vp{0, 0, (FLOAT)w, (FLOAT)h, 0, 1};
    D3D12_RECT sc{0, 0, (LONG)w, (LONG)h};
    L->RSSetViewports(1, &vp);
    L->RSSetScissorRects(1, &sc);
    L->SetDescriptorHeaps(1, &c.heap);
    L->SetGraphicsRootSignature(c.root);
    L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (UINT i = 0; i < n && i < kMaxPlanes; i++) {
        L->SetPipelineState(i == 0 ? c.opaque : c.blend);
        uint32_t k[5];
        memcpy(k, uv[i], 16);
        k[4] = first + i;
        L->SetGraphicsRoot32BitConstants(0, 5, k, 0);
        L->DrawInstanced(3, 1, 0, 0);
    }
    return true;
}
