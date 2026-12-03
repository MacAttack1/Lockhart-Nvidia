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

// ---- FidelityFX upscale stand-in -------------------------------------------------------------
// As a Series S the game renders its scene below the output size and asks FSR (ffxDispatch, desc
// type 0x10001) to upscale it into its output texture; with no upscaler the output stayed black
// - the world came up black whenever the scene showed. Until AMD's PC FSR is wired in, the shim
// (lh_ffx) has Lockhart record a plain bilinear upscale of the colour into the output on the
// game's own command list: the picture without FSR's sharpening and temporal reconstruction.
struct Upscaler {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineState* packPso = nullptr;  // writes packed texels into `staging` (outputs with no UAV)
    ID3D12Resource* staging = nullptr;       // raw UAV buffer copied into such an output
    UINT64 stagingBytes = 0;
    ID3D12DescriptorHeap* heap = nullptr;  // a ring of SRV/UAV pairs; the GPU is done with old ones (every submission is waited for)
    UINT inc = 0, next = 0;
    bool broken = false;
};
Upscaler g_upscale;
constexpr UINT kUpscaleSlots = 256;
bool upscale_ready() {
    Upscaler& u = g_upscale;
    if (u.pso) return true;
    if (u.broken || !g_pcDevice) return false;
    const char* hlsl =
        "struct C { uint src; uint dst; uint rw; uint rh; uint ow; uint oh; };\n"
        "ConstantBuffer<C> c : register(b0);\n"
        "SamplerState s : register(s0);\n"
        "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "    if (id.x >= c.ow || id.y >= c.oh) return;\n"
        "    Texture2D<float4> t = ResourceDescriptorHeap[c.src];\n"
        "    RWTexture2D<float4> o = ResourceDescriptorHeap[c.dst];\n"
        "    uint tw, th;\n"
        "    t.GetDimensions(tw, th);\n"
        "    float2 uv = (float2(id.xy) + 0.5) / float2(c.ow, c.oh) * float2(c.rw, c.rh) / float2(tw, th);\n"
        "    o[id.xy] = t.SampleLevel(s, uv, 0);\n"
        "}\n";
    // The game's output may have no UAV (or render target) on PC: its format can be one PC cannot
    // store to from a shader (R9G9B9E5 on the user's run). This variant packs each texel itself
    // into a raw buffer laid out as the output's footprint, which a copy then puts into the output.
    const char* packHlsl =
        "struct C { uint src; uint dst; uint rw; uint rh; uint ow; uint oh; uint fmt; uint pitch; };\n"
        "ConstantBuffer<C> c : register(b0);\n"
        "SamplerState s : register(s0);\n"
        "uint un(float v, float m) { return (uint)round(saturate(v) * m); }\n"
        "float3 srgb(float3 l) { l = saturate(l); return lerp(1.055 * pow(l, 1.0 / 2.4) - 0.055, l * 12.92, step(l, 0.0031308)); }\n"
        "uint rgb9e5(float3 v) {\n"
        "    const float mx = 65408.0;\n"
        "    v = clamp(v, 0.0, mx);\n"
        "    float m = max(v.r, max(v.g, v.b));\n"
        "    int e = max(-16, (int)floor(log2(max(m, 1e-30)))) + 1 + 15;\n"
        "    float d = exp2((float)(e - 15 - 9));\n"
        "    if ((uint)floor(m / d + 0.5) == 512) { d *= 2.0; e += 1; }\n"
        "    uint3 q = (uint3)floor(v / d + 0.5);\n"
        "    return q.r | (q.g << 9) | (q.b << 18) | ((uint)e << 27);\n"
        "}\n"
        "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "    if (id.x >= c.ow || id.y >= c.oh) return;\n"
        "    Texture2D<float4> t = ResourceDescriptorHeap[c.src];\n"
        "    RWByteAddressBuffer o = ResourceDescriptorHeap[c.dst];\n"
        "    uint tw, th;\n"
        "    t.GetDimensions(tw, th);\n"
        "    float2 uv = (float2(id.xy) + 0.5) / float2(c.ow, c.oh) * float2(c.rw, c.rh) / float2(tw, th);\n"
        "    float4 v = t.SampleLevel(s, uv, 0);\n"
        "    uint at = id.y * c.pitch;\n"
        "    if (c.fmt == 10) {\n"
        "        uint4 h = f32tof16(v);\n"
        "        o.Store2(at + id.x * 8, uint2(h.x | (h.y << 16), h.z | (h.w << 16)));\n"
        "        return;\n"
        "    }\n"
        "    uint w = 0;\n"
        "    if (c.fmt == 67) w = rgb9e5(v.rgb);\n"
        "    else if (c.fmt == 26) { uint3 h = f32tof16(max(v.rgb, 0.0)); w = ((h.x >> 4) & 0x7FF) | (((h.y >> 4) & 0x7FF) << 11) | (((h.z >> 5) & 0x3FF) << 22); }\n"
        "    else if (c.fmt == 24) w = un(v.r, 1023) | (un(v.g, 1023) << 10) | (un(v.b, 1023) << 20) | (un(v.a, 3) << 30);\n"
        "    else {\n"
        "        if (c.fmt == 29 || c.fmt == 91) v.rgb = srgb(v.rgb);\n"
        "        if (c.fmt == 87 || c.fmt == 91) v = v.bgra;\n"
        "        w = un(v.r, 255) | (un(v.g, 255) << 8) | (un(v.b, 255) << 16) | (un(v.a, 255) << 24);\n"
        "    }\n"
        "    o.Store(at + id.x * 4, w);\n"
        "}\n";
    std::string why;
    AcquireSRWLockExclusive(&g_rectLock);
    const std::vector<uint8_t> cs = rect_compile(hlsl, 6, &why, "cs");
    std::string packWhy;
    const std::vector<uint8_t> packCs = rect_compile(packHlsl, 6, &packWhy, "cs");
    ReleaseSRWLockExclusive(&g_rectLock);
    if (packCs.empty()) lh::log("FidelityFX stand-in: packing shader not compiled (%s)", packWhy.c_str());
    if (cs.empty()) {
        lh::log("FidelityFX stand-in: upscale shader not compiled (%s) - the scene stays black", why.c_str());
        u.broken = true;
        return false;
    }
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants = {0, 0, 8};
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC sd{};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    sd.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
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
    HRESULT hr = ser ? ser(&rd, &blob, &err) : E_FAIL;
    if (SUCCEEDED(hr)) {
        hr = g_pcDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                             (void**)&u.root);
        blob->Release();
    }
    if (err) err->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = u.root;
    pd.CS = {cs.data(), cs.size()};
    if (SUCCEEDED(hr)) hr = g_pcDevice->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&u.pso);
    if (SUCCEEDED(hr) && !packCs.empty()) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pk = pd;
        pk.CS = {packCs.data(), packCs.size()};
        const HRESULT ph = g_pcDevice->CreateComputePipelineState(&pk, __uuidof(ID3D12PipelineState), (void**)&u.packPso);
        if (FAILED(ph)) {
            lh::log("FidelityFX stand-in: packing pipeline not made (0x%08lX)", (unsigned long)ph);
            u.packPso = nullptr;
        }
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kUpscaleSlots * 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = g_pcDevice->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&u.heap);
    if (FAILED(hr)) {
        lh::log("FidelityFX stand-in: pipeline not made (0x%08lX) - the scene stays black", (unsigned long)hr);
        u.broken = true;
        if (u.pso) u.pso->Release();
        u.pso = nullptr;
        return false;
    }
    u.inc = g_pcDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    lh::log("FidelityFX stand-in: bilinear upscale ready (AMD's FSR is not wired in yet)");
    return true;
}
// Output formats the packing shader writes (DXGI numbers): R16G16B16A16_FLOAT, R10G10B10A2_UNORM,
// R11G11B10_FLOAT, R8G8B8A8_UNORM(_SRGB), R9G9B9E5_SHAREDEXP, B8G8R8A8_UNORM(_SRGB).
bool u_packable(UINT f) { return f == 10 || f == 24 || f == 26 || f == 28 || f == 29 || f == 67 || f == 87 || f == 91; }
// A staging buffer that was outgrown: let go after the frames in flight (as retired resources are).
void retire_staging(ID3D12Resource* r) {
    static std::vector<std::pair<uint64_t, ID3D12Resource*>> old;
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    for (size_t i = 0; i < old.size();)
        if (old[i].first + 3 <= (uint64_t)g_presents) { old[i].second->Release(); old[i] = old.back(); old.pop_back(); }
        else i++;
    old.push_back({(uint64_t)g_presents, r});
    ReleaseSRWLockExclusive(&lock);
}
// Records the upscale of `color` (its top-left rw x rh) into all of `output` on the game's list.
bool upscale_record(void* gameList, void* gameColor, void* gameOutput, UINT rw, UINT rh) {
    if (!gameList || !upscale_ready()) return false;
    ID3D12Resource* src = res_real(gameColor);
    ID3D12Resource* dst = res_real(gameOutput);
    static volatile LONG told = 0;
    if (!src || !dst) {
        if (InterlockedIncrement(&told) <= 4) lh::log("FidelityFX stand-in: colour or output is not a resource Lockhart knows");
        return false;
    }
    const D3D12_RESOURCE_DESC sd = src->GetDesc(), dd = dst->GetDesc();
    // Without a UAV on the output the texels are packed into a buffer and copied in (see packHlsl).
    const bool direct = (dd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const UINT bpp = dd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
    const bool packable = u_packable((UINT)dd.Format);
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        (!direct && (!packable || !g_upscale.packPso || dd.MipLevels > 1 || dd.DepthOrArraySize > 1)) ||
        sd.SampleDesc.Count > 1 || dd.SampleDesc.Count > 1) {
        if (InterlockedIncrement(&told) <= 4)
            lh::log("FidelityFX stand-in: colour %llux%u (format %d) -> output %llux%u (format %d, flags 0x%x) cannot be done here",
                    sd.Width, sd.Height, (int)sd.Format, dd.Width, dd.Height, (int)dd.Format, (unsigned)dd.Flags);
        return false;
    }
    Upscaler& u = g_upscale;
    const UINT ow = (UINT)dd.Width, oh = dd.Height;
    const UINT pitch = (ow * bpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    if (!direct && u.stagingBytes < (UINT64)pitch * oh) {
        // Grown only; the old buffer is let go once the GPU is done (every submission is waited for).
        if (u.staging) retire_staging(u.staging);
        u.staging = nullptr;
        u.stagingBytes = 0;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (UINT64)pitch * oh;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const HRESULT hr = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                               __uuidof(ID3D12Resource), (void**)&u.staging);
        if (FAILED(hr)) {
            u.staging = nullptr;
            lh::log("FidelityFX stand-in: staging buffer of %llu bytes not made (0x%08lX)", bd.Width, (unsigned long)hr);
            return false;
        }
        u.stagingBytes = bd.Width;
    }
    const UINT slot = (UINT)(InterlockedIncrement((volatile LONG*)&u.next) % kUpscaleSlots) * 2;
    D3D12_CPU_DESCRIPTOR_HANDLE h = u.heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)slot * u.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = (DXGI_FORMAT)host_view_format(src, (UINT)sd.Format, 'S');
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g_pcDevice->CreateShaderResourceView(src, &sv, h);
    h.ptr += u.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    if (direct) {
        uv.Format = (DXGI_FORMAT)host_view_format(dst, (UINT)dd.Format, 'U');
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_pcDevice->CreateUnorderedAccessView(dst, nullptr, &uv, h);
    } else {
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = (UINT)(u.stagingBytes / 4);
        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        g_pcDevice->CreateUnorderedAccessView(u.staging, nullptr, &uv, h);
    }
    ListState* s = list_state(gameList);
    ID3D12GraphicsCommandList* L = rl(gameList);
    move_to(s, L, src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto barrier = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER rb{};
        rb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rb.Transition.pResource = u.staging;
        rb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        rb.Transition.StateBefore = a;
        rb.Transition.StateAfter = b;
        L->ResourceBarrier(1, &rb);
    };
    if (direct) move_to(s, L, dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    else barrier(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    L->SetDescriptorHeaps(1, &u.heap);
    L->SetComputeRootSignature(u.root);
    L->SetPipelineState(direct ? u.pso : u.packPso);
    const uint32_t k[8] = {slot, slot + 1, rw ? rw : (UINT)sd.Width, rh ? rh : sd.Height, ow, oh, (UINT)dd.Format, pitch};
    L->SetComputeRoot32BitConstants(0, 8, k, 0);
    L->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    log_op(gameList, s, 'D', (ow + 7) / 8, (oh + 7) / 8, 1, "Lockhart's FidelityFX stand-in");
    if (!direct) {
        barrier(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        move_to(s, L, dst, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = dst;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = 0;
        from.pResource = u.staging;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = 0;
        from.PlacedFootprint.Footprint = {dd.Format, ow, oh, 1, pitch};
        L->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    // The game's own heaps, root signatures and pipeline go back on at its next draw or dispatch.
    s->boundHeaps[0] = s->boundHeaps[1] = nullptr;
    s->boundRoot[0] = s->boundRoot[1] = nullptr;
    s->boundPso = nullptr;
    static volatile LONG done = 0;
    if (InterlockedIncrement(&done) <= 2)
        lh::log("FidelityFX stand-in: upscaled %ux%u of a %llux%u colour into %ux%u (format %d, %s)", k[2], k[3], sd.Width, sd.Height,
                ow, oh, (int)dd.Format, direct ? "written directly" : "packed and copied");
    return true;
}
