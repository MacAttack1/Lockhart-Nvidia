// rect_gs_compile.h - compiles rect_gs.h's geometry stage with dxcompiler.dll, once per vertex
// translation. Included inside d3d12.cpp's anonymous namespace after translated_host.h.
//
// dxcompiler.dll and dxil.dll (Windows SDK; dxil.dll signs the result so the driver takes it)
// are loaded from the game folder, where `lockhart install` copies them. Without them
// rectangle pipelines are refused and rectangle draws are skipped (both logged).

// <dxcapi.h> (LH_HAVE_DXC) and rect_gs.h are included at the top of d3d12.cpp.

struct RectGs {
    std::vector<uint8_t> dxil;  // empty: none could be made (the reason was logged)
};
SRWLOCK g_rectLock = SRWLOCK_INIT;  // also serialises the compiler (its objects are single-threaded)
std::map<const lh::vsh::HostShader*, RectGs*>* g_rectGs;
volatile LONG g_rectMade = 0, g_rectRefused = 0;

#if LH_HAVE_DXC
IDxcCompiler3* rect_compiler() {
    static IDxcCompiler3* c = [] {
        IDxcCompiler3* out = nullptr;
        std::wstring dir = lh::game_dir();
        HMODULE m = LoadLibraryExW((dir + L"\\dxcompiler.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) m = LoadLibraryW(L"dxcompiler.dll");
        auto create = m ? (DxcCreateInstanceProc)GetProcAddress(m, "DxcCreateInstance") : nullptr;
        HRESULT hr = create ? create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (void**)&out) : E_FAIL;
        wchar_t path[MAX_PATH] = L"(not found)";
        if (m) GetModuleFileNameW(m, path, MAX_PATH);
        lh::log("rectangles: shader compiler %ls -> 0x%08lX%s", path, (unsigned long)hr,
                m ? "" : " - run `lockhart install` (it copies dxcompiler.dll and dxil.dll from the Windows SDK)");
        return out;
    }();
    return c;
}
#endif

// Compiles the HLSL for shader model 6.<minor>; the DXIL container, or empty with `why` set.
std::vector<uint8_t> rect_compile(const std::string& hlsl, uint32_t minor, std::string* why, const char* stage = "gs") {
    std::vector<uint8_t> out;
#if LH_HAVE_DXC
    IDxcCompiler3* c = rect_compiler();
    if (!c) {
        *why = "no shader compiler (dxcompiler.dll)";
        return out;
    }
    wchar_t target[16];
    swprintf(target, 16, L"%hs_6_%u", stage, minor);
    // -Gis: strict IEEE (the corner test compares floats exactly, as rect.rs does).
    LPCWSTR args[] = {L"-E", L"main", L"-T", target, L"-Gis", L"-HV", L"2021", L"-Qstrip_debug", L"-Qstrip_reflect"};
    DxcBuffer src{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    IDxcResult* r = nullptr;
    HRESULT hr = c->Compile(&src, args, (UINT32)(sizeof(args) / sizeof(args[0])), nullptr, __uuidof(IDxcResult), (void**)&r);
    if (FAILED(hr) || !r) {
        *why = "Compile -> " + std::to_string((unsigned long)hr);
        return out;
    }
    HRESULT status = E_FAIL;
    r->GetStatus(&status);
    if (FAILED(status)) {
        IDxcBlobUtf8* err = nullptr;
        r->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (void**)&err, nullptr);
        *why = std::string("compile errors: ") + (err && err->GetStringPointer() ? err->GetStringPointer() : "(none given)");
        if (err) err->Release();
        r->Release();
        return out;
    }
    IDxcBlob* obj = nullptr;
    r->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), (void**)&obj, nullptr);
    if (obj && obj->GetBufferSize()) {
        auto* p = (const uint8_t*)obj->GetBufferPointer();
        out.assign(p, p + obj->GetBufferSize());
    } else {
        *why = "the compiler gave no object";
    }
    if (obj) obj->Release();
    r->Release();
#else
    (void)hlsl;
    (void)minor;
    (void)stage;
    *why = "Lockhart was built without dxcapi.h (Windows SDK)";
#endif
    return out;
}

// The rectangle geometry stage for a vertex translation (and the pixel translation it is drawn
// with, or nullptr); nullptr when there is none (logged with the reason, first few).
const std::vector<uint8_t>* rect_gs_for(const lh::vsh::HostShader* vs, const lh::vsh::HostShader* ps) {
    if (!vs) return nullptr;
    using namespace lh::rectgs;
    // A pixel shader that reads a primitive id the vertex shader does not write: not provided for.
    auto refuse = [](const std::string& why) {
        LONG k = InterlockedIncrement(&g_rectRefused);
        if (k <= 12 || (k & (k - 1)) == 0) lh::log("rectangles: no geometry stage (%ld so far): %s", k, why.c_str());
    };
    std::vector<SigEl> vsOut, psIn;
    if (ps && parse_signature(ps->dxil.data(), ps->dxil.size(), "ISG1", &psIn) &&
        parse_signature(vs->dxil.data(), vs->dxil.size(), "OSG1", &vsOut)) {
        for (const SigEl& e : psIn) {
            if (e.sysValue != kSvPrimitiveId) continue;
            bool written = false;
            for (const SigEl& o : vsOut) written |= o.sysValue == kSvPrimitiveId;
            if (!written) {
                refuse("the pixel shader reads SV_PrimitiveID");
                return nullptr;
            }
        }
    }
    AcquireSRWLockExclusive(&g_rectLock);
    if (!g_rectGs) g_rectGs = new std::map<const lh::vsh::HostShader*, RectGs*>;
    RectGs*& slot = (*g_rectGs)[vs];
    if (!slot) {
        slot = new RectGs;
        std::string why;
        uint32_t major = 0, minor = 0;
        if (!parse_signature(vs->dxil.data(), vs->dxil.size(), "OSG1", &vsOut)) why = "the vertex translation has no readable OSG1";
        else if (!shader_model(vs->dxil.data(), vs->dxil.size(), &major, &minor)) why = "the vertex translation's shader model is not 6.x";
        std::string hlsl = why.empty() ? make_hlsl(vsOut, &why) : std::string();
        std::vector<uint8_t> gs = why.empty() ? rect_compile(hlsl, minor, &why) : std::vector<uint8_t>();
        std::vector<SigEl> gsIn, gsOut;
        if (why.empty()) {
            if (!parse_signature(gs.data(), gs.size(), "ISG1", &gsIn) || !parse_signature(gs.data(), gs.size(), "OSG1", &gsOut))
                why = "the compiled shader has no readable signatures";
            else if (!same_signature(vsOut, gsIn, &why)) why = "inputs differ from the vertex outputs: " + why;
            else if (!same_signature(vsOut, gsOut, &why)) why = "outputs differ from the vertex outputs: " + why;
        }
        if (why.empty()) {
            slot->dxil = std::move(gs);
            LONG k = InterlockedIncrement(&g_rectMade);
            if (k <= 3 || (k & (k - 1)) == 0)
                lh::log("rectangles: geometry stage made (%ld so far; %zu vertex outputs, gs_6_%u, %zu bytes)", k, vsOut.size(), minor,
                        slot->dxil.size());
        } else {
            refuse(why);
            static volatile LONG shown = 0;
            if (!hlsl.empty() && InterlockedIncrement(&shown) <= 2) lh::log("rectangles: the HLSL was:\n%s", hlsl.c_str());
        }
    }
    const std::vector<uint8_t>* r = slot->dxil.empty() ? nullptr : &slot->dxil;
    ReleaseSRWLockExclusive(&g_rectLock);
    return r;
}
