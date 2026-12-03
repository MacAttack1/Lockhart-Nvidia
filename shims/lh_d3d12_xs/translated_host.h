// translated_host.h - pipelines from VIctory's offline translations (see vsh.h).
// Included inside d3d12.cpp's anonymous namespace, after <d3d12.h>, vsh.h and pc_d3d12().
//
// A translated program does not use the title's root signature. Like VIctory
// (crates/victory-gpu/src/pipeline/host.rs), each pipeline gets a host root signature built
// from what its translated stages declare:
//   * the user-data buffer: root constants b0 space 0, one parameter per stage that reads any
//     (filled at draw time from the title's root arguments, VSH1 user_data),
//   * title root CBV/SRV/UAV parameter n -> root descriptor b/t/u<n> space 1,
//   * the host's own root views (strides, memory directory, faults, ...) at t/u 250..255 space 1,
//   * immediate samplers -> static samplers s<n> space 0, per stage visibility,
//   * flags: input assembler (graphics) + direct heap indexing (CBV/SRV/UAV and samplers).
// Root views are root descriptors here (VIctory's VICTORY_ROOT_SRV_DIRECT form); VIctory's
// default bounds title SRV/UAVs with one-descriptor tables, which can come later.
// shortcut: draw-time binding (user data, memory directory, view tables) is not done yet;
// these pipelines can be created, not yet drawn with correct inputs.

struct TranslatedStage {
    const lh::vsh::HostShader* shader;
    D3D12_SHADER_VISIBILITY visibility;
};

// Where each stage's inputs live in the host root signature, for draw-time binding.
struct StageBinding {
    const lh::vsh::HostShader* shader = nullptr;
    int userDataParam = -1;  // root constants parameter, or -1
    uint32_t userDataDwords = 0;
    struct View { uint8_t slot; uint8_t kind; uint32_t param; };  // kind: 0 CBV, 1 SRV, 2 UAV
    std::vector<View> views;
};

struct TranslatedPipeline {
    ID3D12RootSignature* hostRoot = nullptr;
    void* titleRoot = nullptr;  // the title's (wrapped) root signature: user data comes from its arguments
    bool compute = false;
    bool rects = false;  // has the rectangle-list geometry stage (draws topology 17 as triangle lists)
    std::vector<uint32_t> tables;  // the title root signature's tables (d3d12.cpp root_tables)
    std::vector<StageBinding> stages;
    std::string state;  // census: rasterizer, input layout (filled at creation)
};

SRWLOCK g_txLock = SRWLOCK_INIT;
std::map<std::string, lh::vsh::HostShader*>* g_txShaders;      // file name -> translation (nullptr: missing)
std::map<std::string, ID3D12RootSignature*>* g_txRoots;        // serialized blob -> root signature
std::map<void*, TranslatedPipeline*>* g_txPipelines;           // wrapped pipeline -> its bindings
volatile LONG g_txFound = 0, g_txMissing = 0;

const std::wstring& translated_dir() {
    static std::wstring dir = [] {
        wchar_t env[MAX_PATH];
        std::wstring d = GetEnvironmentVariableW(L"LH_SHADERS", env, MAX_PATH) ? std::wstring(env)
                                                                                 : lh::game_dir() + L"\\_lockhart\\translated";
        // Log the exporter's manifest once: the host settings the translations assume.
        std::string manifest;
        HANDLE f = CreateFileW((d + L"\\manifest.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            char buf[1024];
            DWORD n = 0;
            if (ReadFile(f, buf, sizeof(buf) - 1, &n, nullptr)) manifest.assign(buf, n);
            CloseHandle(f);
        }
        for (char& c : manifest)
            if (c == '\n' || c == '\r') c = ';';
        lh::log("translated shaders: folder %ls - %s", d.c_str(),
                manifest.empty() ? "NO manifest.txt (run `victory lockhart-export <dump> --out <folder>` first)" : manifest.c_str());
        return d;
    }();
    return dir;
}

bool read_whole_file(const std::wstring& path, std::vector<uint8_t>* out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20);
    if (ok) {
        out->resize((size_t)size.QuadPart);
        DWORD n = 0;
        ok = ReadFile(f, out->data(), (DWORD)out->size(), &n, nullptr) && n == out->size();
    }
    CloseHandle(f);
    return ok;
}

// The translation of a title container (its first 32 bytes must be readable), or nullptr.
const lh::vsh::HostShader* find_translation(const void* container, size_t size, bool masked) {
    uint8_t head[32];
    if (!container || size < 32 || !safe_read_bytes(head, container, 32) || memcmp(head, "DXBC", 4) != 0) return nullptr;
    const std::string name = lh::vsh::file_name(head, masked);
    AcquireSRWLockShared(&g_txLock);
    if (g_txShaders) {
        auto it = g_txShaders->find(name);
        if (it != g_txShaders->end()) {
            auto* s = it->second;
            ReleaseSRWLockShared(&g_txLock);
            return s;
        }
    }
    ReleaseSRWLockShared(&g_txLock);
    std::vector<uint8_t> bytes;
    lh::vsh::HostShader* s = new lh::vsh::HostShader;
    std::wstring path = translated_dir() + L"\\" + std::wstring(name.begin(), name.end());
    if (!read_whole_file(path, &bytes) || !lh::vsh::decode(bytes.data(), bytes.size(), s)) {
        delete s;
        s = nullptr;
    }
    LONG k = InterlockedIncrement(s ? &g_txFound : &g_txMissing);
    if (!s && (k & (k - 1)) == 0) lh::log("translated shaders: %s not found (%ld missing so far)", name.c_str(), k);
    AcquireSRWLockExclusive(&g_txLock);
    if (!g_txShaders) g_txShaders = new std::map<std::string, lh::vsh::HostShader*>;
    auto ins = g_txShaders->emplace(name, s);
    if (!ins.second) {  // another thread loaded it first
        delete s;
        s = ins.first->second;
    }
    ReleaseSRWLockExclusive(&g_txLock);
    return s;
}

bool is_host_view(uint8_t slot, bool uav) {
    using namespace lh::vsh;
    if (uav) return slot == kSlotFaults || slot == kSlotSampled || slot == kSlotTableStrides /* meet */ ||
                    slot == kSlotViewAddresses /* pair misses */;
    return slot == kSlotStrides || slot == kSlotTableStrides || slot == kSlotViewAddresses || slot == kSlotMemory ||
           (slot >= kSlotTlasBase && slot <= kSlotTlasMax);
}

// Builds (or reuses) the host root signature for a translated pipeline and fills `out` with
// where every stage's inputs went. nullptr on failure (logged).
ID3D12RootSignature* host_root_signature(ID3D12Device* dev, const TranslatedStage* stages, size_t n, bool compute,
                                         std::vector<StageBinding>* out) {
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    out->clear();
    for (size_t i = 0; i < n; i++) {
        const lh::vsh::HostShader& t = *stages[i].shader;
        StageBinding b;
        b.shader = stages[i].shader;
        b.userDataDwords = t.user_data_dwords();
        if (b.userDataDwords) {
            b.userDataParam = (int)params.size();
            D3D12_ROOT_PARAMETER1 p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants = {0, lh::vsh::kUserDataSpace, b.userDataDwords};
            p.ShaderVisibility = stages[i].visibility;
            params.push_back(p);
        }
        const std::vector<uint8_t>* lists[3] = {&t.rootCbvs, &t.rootSrvs, &t.rootUavs};
        const D3D12_ROOT_PARAMETER_TYPE kinds[3] = {D3D12_ROOT_PARAMETER_TYPE_CBV, D3D12_ROOT_PARAMETER_TYPE_SRV,
                                                     D3D12_ROOT_PARAMETER_TYPE_UAV};
        for (int k = 0; k < 3; k++) {
            for (uint8_t slot : *lists[k]) {
                b.views.push_back({slot, (uint8_t)k, (uint32_t)params.size()});
                D3D12_ROOT_PARAMETER1 p{};
                p.ParameterType = kinds[k];
                p.Descriptor = {slot, lh::vsh::kRootViewSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                p.ShaderVisibility = stages[i].visibility;
                params.push_back(p);
            }
        }
        for (size_t s = 0; s < t.staticSamplers.size(); s++) {
            const lh::vsh::StaticSampler& m = t.staticSamplers[s];
            D3D12_STATIC_SAMPLER_DESC d{};
            d.Filter = (D3D12_FILTER)m.host_filter(false);
            d.AddressU = (D3D12_TEXTURE_ADDRESS_MODE)m.address[0];
            d.AddressV = (D3D12_TEXTURE_ADDRESS_MODE)m.address[1];
            d.AddressW = (D3D12_TEXTURE_ADDRESS_MODE)m.address[2];
            d.MipLODBias = m.host_bias();
            d.MaxAnisotropy = m.maxAnisotropy;
            d.ComparisonFunc = (D3D12_COMPARISON_FUNC)m.comparison;
            d.BorderColor = (D3D12_STATIC_BORDER_COLOR)m.border;
            d.MinLOD = m.minLod;
            d.MaxLOD = m.maxLod;
            d.ShaderRegister = (UINT)s;
            d.RegisterSpace = lh::vsh::kSamplerSpace;
            d.ShaderVisibility = stages[i].visibility;
            samplers.push_back(d);
        }
        out->push_back(std::move(b));
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = (UINT)params.size();
    desc.Desc_1_1.pParameters = params.data();
    desc.Desc_1_1.NumStaticSamplers = (UINT)samplers.size();
    desc.Desc_1_1.pStaticSamplers = samplers.data();
    desc.Desc_1_1.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)(
        (compute ? 0 : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) |
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
    typedef HRESULT(WINAPI * SerFn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static auto ser = (SerFn)GetProcAddress(pc_d3d12(), "D3D12SerializeVersionedRootSignature");
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (!ser || FAILED(ser(&desc, &blob, &err))) {
        static volatile LONG logged = 0;
        if (InterlockedIncrement(&logged) <= 8)
            lh::log("translated shaders: host root signature (%zu parameters, %zu samplers) not serializable: %s", params.size(),
                    samplers.size(), err ? (const char*)err->GetBufferPointer() : "no serializer");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    std::string key((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
    AcquireSRWLockExclusive(&g_txLock);
    if (!g_txRoots) g_txRoots = new std::map<std::string, ID3D12RootSignature*>;
    auto it = g_txRoots->find(key);
    ID3D12RootSignature* root = it != g_txRoots->end() ? it->second : nullptr;
    if (!root) {
        if (SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                               (void**)&root)))
            g_txRoots->emplace(key, root);
        else
            root = nullptr;
    }
    ReleaseSRWLockExclusive(&g_txLock);
    blob->Release();
    return root;
}

void remember_pipeline(void* wrapped, TranslatedPipeline* p) {
    AcquireSRWLockExclusive(&g_txLock);
    if (!g_txPipelines) g_txPipelines = new std::map<void*, TranslatedPipeline*>;
    (*g_txPipelines)[wrapped] = p;
    ReleaseSRWLockExclusive(&g_txLock);
}

const TranslatedPipeline* translated_pipeline(void* wrapped) {
    AcquireSRWLockShared(&g_txLock);
    const TranslatedPipeline* p = nullptr;
    if (g_txPipelines) {
        auto it = g_txPipelines->find(wrapped);
        if (it != g_txPipelines->end()) p = it->second;
    }
    ReleaseSRWLockShared(&g_txLock);
    return p;
}
