// present.h - queue #32 PresentX: show the game's finished frame in its window.
// Included inside d3d12.cpp's anonymous namespace, after QueueData, res_real() and dxgi_factory().
//
// PresentX(planes, D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes, D3D12XBOX_PRESENT_PARAMETERS*).
// Each plane starts { UINT64 token; UINT resourceCount; ID3D12Resource* const* resources; }
// (VIctory crates/victory-gpu/src/queue.rs Plane / RetailPlane, 72 bytes a plane). Plane 0's
// first resource is the frame.
//
// The game's own window ("Americas") never pumps messages on PC (on the console nothing needs
// it), so anything that sends it a message from another thread - GetWindowText, DXGI swap-chain
// creation - blocks forever; the render thread then stalls and the game's watchdog crashes on
// purpose after 30 s (game+0x2215c35, a write to address 0). So Lockhart shows frames in a
// window of its own, run by its own thread with a message loop, and hides the game's window
// (ShowWindowAsync only posts). Closing Lockhart's window ends the game.
// Lockhart keeps a DXGI flip-model swap chain on that window, sized and formatted like the
// frame resource (the window stretches it),
// and per present copies the resource into the current swap-chain buffer on the same queue,
// then presents. The game's resources live in COMMON state on the PC side (its barriers are not
// replayed yet), from which a texture is promoted to COPY_SOURCE implicitly.
// LH_NO_PRESENT=1 turns this off.

struct Presenter {
    HWND hwnd = nullptr;
    IDXGISwapChain3* swap = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D12CommandAllocator* alloc[3] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 slotValue[3] = {}, next = 1;
    HANDLE event = nullptr;
    UINT slot = 0;
    bool broken = false;
    // Diagnostic: a few frames read back and summarised (is anything drawn at all?).
    ID3D12Resource* readback = nullptr;
    UINT64 readbackSize = 0;
    LONG64 frames = 0;
};
Presenter g_present;
SRWLOCK g_presentLock = SRWLOCK_INIT;

BOOL CALLBACK present_hide_game_windows(HWND h, LPARAM own) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && h != (HWND)own && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        wchar_t title[128] = L"";
        InternalGetWindowText(h, title, 128);  // reads the title without sending a message
        lh::log("present: hiding the game's own window %p \"%ls\" (it does not answer messages on PC)", (void*)h, title);
        ShowWindowAsync(h, SW_HIDE);
    }
    return TRUE;
}

LRESULT CALLBACK present_wndproc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
        case WM_CLOSE:
            lh::log("present: window closed - ending the game");
            TerminateProcess(GetCurrentProcess(), 0);
            return 0;
        case WM_ERASEBKGND:
            return 1;  // the swap chain paints everything
    }
    return DefWindowProcW(h, msg, w, l);
}

// Lockhart's window, made on its own thread so it always answers messages.
HWND present_window(UINT width, UINT height) {
    static HWND hwnd = [&] {
        struct Start { UINT w, h; HANDLE ready; HWND out; } st{width, height, CreateEventW(nullptr, TRUE, FALSE, nullptr), nullptr};
        HANDLE t = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            Start* st = (Start*)p;
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = present_wndproc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
            wc.lpszClassName = L"LockhartGameWindow";
            // The game's logo as the window's icon: lockhart.ico, which `lockhart install` makes in
            // the game folder (the process's current folder) from the dump's own xbs_logo_*.png.
            std::wstring ico = lh::game_dir() + L"\\lockhart.ico";
            wc.hIcon = (HICON)LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE);
            wc.hIconSm = (HICON)LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                           GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE);
            RegisterClassExW(&wc);
            // 1280x720 client area (or the frame's, if smaller), centred on the primary screen.
            UINT cw = st->w < 1280 ? st->w : 1280, ch = st->w ? (UINT)((uint64_t)cw * st->h / st->w) : 720;
            RECT r{0, 0, (LONG)cw, (LONG)ch};
            AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
            int ww = r.right - r.left, wh = r.bottom - r.top;
            int x = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;
            st->out = CreateWindowExW(0, wc.lpszClassName, L"Americas", WS_OVERLAPPEDWINDOW, x > 0 ? x : 0, y > 0 ? y : 0,
                                      ww, wh, nullptr, nullptr, wc.hInstance, nullptr);
            if (st->out) {
                ShowWindow(st->out, SW_SHOW);
                SetForegroundWindow(st->out);
            }
            SetEvent(st->ready);
            if (!st->out) return 1;
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            return 0;
        }, &st, 0, nullptr);
        if (t) {
            WaitForSingleObject(st.ready, 5000);
            CloseHandle(t);
        }
        CloseHandle(st.ready);
        if (st.out) {
            lh::log("present: Lockhart window %p (game frames are shown here)", (void*)st.out);
            EnumWindows(present_hide_game_windows, (LPARAM)st.out);
        } else {
            lh::log("present: could not create Lockhart's window (error %lu)", GetLastError());
        }
        return st.out;
    }();
    return hwnd;
}

DXGI_FORMAT present_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

void present_release(Presenter& p) {
    if (p.fence && p.event && p.queue) {  // let everything in flight finish first
        p.queue->Signal(p.fence, p.next);
        if (p.fence->GetCompletedValue() < p.next && SUCCEEDED(p.fence->SetEventOnCompletion(p.next, p.event)))
            WaitForSingleObject(p.event, 2000);
        p.next++;
    }
    if (p.swap) p.swap->Release();
    p.swap = nullptr;
    p.queue = nullptr;
    p.width = p.height = 0;
}

// Returns false (and logs once per reason) when this frame can't be shown.
bool present_setup(Presenter& p, ID3D12CommandQueue* queue, const D3D12_RESOURCE_DESC& d, DXGI_FORMAT f) {
    if (!p.hwnd) {
        p.hwnd = present_window((UINT)d.Width, d.Height);
        if (!p.hwnd) {
            p.broken = true;
            return false;
        }
    }
    ID3D12Device* dev = g_pcDevice;
    if (!dev) return false;
    if (!p.list) {
        for (auto& a : p.alloc)
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a)))
                return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.alloc[0], nullptr,
                                          __uuidof(ID3D12GraphicsCommandList), (void**)&p.list)))
            return false;
        p.list->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&p.fence))) return false;
        p.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (p.swap && p.queue != queue) present_release(p);
    if (p.swap && (p.width != (UINT)d.Width || p.height != d.Height || p.format != f)) {
        present_release(p);  // simplest correct resize: a new swap chain
    }
    if (!p.swap) {
        IDXGIFactory2* f2 = nullptr;
        IDXGIFactory1* f1 = dxgi_factory();
        if (!f1 || FAILED(f1->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2))) return false;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = (UINT)d.Width;
        sd.Height = d.Height;
        sd.Format = f;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        IDXGISwapChain1* sc1 = nullptr;
        HRESULT hr = f2->CreateSwapChainForHwnd(queue, p.hwnd, &sd, nullptr, nullptr, &sc1);
        if (SUCCEEDED(hr)) {
            hr = sc1->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&p.swap);
            sc1->Release();
            f2->MakeWindowAssociation(p.hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        f2->Release();
        if (FAILED(hr) || !p.swap) {
            lh::log("present: CreateSwapChainForHwnd(%ux%u, format %d) failed 0x%08lX", sd.Width, sd.Height, (int)f,
                    (unsigned long)hr);
            p.swap = nullptr;
            p.broken = true;
            return false;
        }
        p.queue = queue;
        p.width = sd.Width;
        p.height = sd.Height;
        p.format = f;
        lh::log("present: swap chain %ux%u, format %d, on the game's queue", sd.Width, sd.Height, (int)f);
    }
    return true;
}

// Waits for the frame just shown and logs what it holds: the share of pixels that are not black
// and the average colour (8-bit RGBA/BGRA), or the share of non-zero texels (other formats).
void present_summary(Presenter& p, const D3D12_RESOURCE_DESC& d, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, LONG64 k) {
    const UINT64 v = p.slotValue[(p.slot + 2) % 3];
    if (p.fence->GetCompletedValue() < v && SUCCEEDED(p.fence->SetEventOnCompletion(v, p.event))) WaitForSingleObject(p.event, 2000);
    uint8_t* m = nullptr;
    D3D12_RANGE all{0, (SIZE_T)p.readbackSize};
    if (FAILED(p.readback->Map(0, &all, (void**)&m)) || !m) return;
    const UINT f = (UINT)d.Format;
    const bool rgba8 = f == 27 || f == 28 || f == 29 || f == 87 || f == 88 || f == 90 || f == 91;
    const UINT texel = rgba8 || f == 24 || f == 26 ? 4 : (f >= 9 && f <= 14) ? 8 : 4;
    uint64_t n = 0, lit = 0, sum[3] = {}, top[3] = {};
    for (UINT y = 0; y < fp.Footprint.Height; y += 8) {
        const uint8_t* row = m + fp.Offset + (uint64_t)y * fp.Footprint.RowPitch;
        for (UINT x = 0; x < fp.Footprint.Width; x += 8) {
            const uint8_t* t = row + (uint64_t)x * texel;
            n++;
            if (rgba8) {
                if (t[0] | t[1] | t[2]) lit++;
                for (int c = 0; c < 3; c++) {
                    sum[c] += t[c];
                    top[c] = t[c] > top[c] ? t[c] : top[c];
                }
            } else {
                bool any = false;
                for (UINT b = 0; b < texel; b++) any |= t[b] != 0;
                lit += any;
            }
        }
    }
    D3D12_RANGE none{0, 0};
    p.readback->Unmap(0, &none);
    // Sampled every 150 frames; logged at 60, 600, every 3600 - and whenever the picture changed
    // (another screen: a census of the next draws follows, census_on_change).
    static uint64_t last[4] = {~0ull, 0, 0, 0};
    const uint64_t now[4] = {n ? lit * 100 / n : 0, n ? sum[0] / n : 0, n ? sum[1] / n : 0, n ? sum[2] / n : 0};
    bool changed = false;
    for (int c = 0; c < 4; c++) changed |= (now[c] > last[c] ? now[c] - last[c] : last[c] - now[c]) > (c ? 16u : 10u);
    if (last[0] == ~0ull) changed = false;
    memcpy(last, now, sizeof(last));
    if (changed) census_on_change(k);
    if (!changed && k != 60 && k != 600 && k % 3600 != 0) return;
    if (rgba8)
        lh::log("present: frame %lld (%llux%u fmt %u): %.1f%% of sampled pixels not black, average (%llu %llu %llu), brightest "
                "channels (%llu %llu %llu)", (long long)k, (unsigned long long)d.Width, d.Height, f, n ? 100.0 * lit / n : 0.0,
                n ? sum[0] / n : 0, n ? sum[1] / n : 0, n ? sum[2] / n : 0, top[0], top[1], top[2]);
    else
        lh::log("present: frame %lld (%llux%u fmt %u): %.1f%% of sampled texels not zero", (long long)k,
                (unsigned long long)d.Width, d.Height, f, n ? 100.0 * lit / n : 0.0);
}

ID3D12Resource* volatile g_presented = nullptr;  // the PC resource last shown (census compares targets with it)

// Diagnostic: what a texture (subresource 0) holds now - copied out on `queue` and waited for.
// Logs the share of sampled texels that are not zero and, for 8-bit RGBA/BGRA, the average and
// brightest colour and the average alpha. The resource must be in COMMON (where Lockhart leaves
// everything between lists).
void sample_texture(ID3D12CommandQueue* queue, ID3D12Resource* r, const char* label) {
    if (!queue || !r || !g_pcDevice) return;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1) {
        lh::log("sample: %s %p is not a single-sample 2D texture (dim %d, %u samples)", label, (void*)r, (int)d.Dimension,
                d.SampleDesc.Count);
        return;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, bytes = 0;
    g_pcDevice->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &bytes);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* L = nullptr;
    ID3D12Fence* f = nullptr;
    const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
    if (SUCCEEDED(g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      __uuidof(ID3D12Resource), (void**)&rb)) &&
        SUCCEEDED(g_pcDevice->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), (void**)&al)) &&
        SUCCEEDED(g_pcDevice->CreateCommandList(0, type, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&L)) &&
        SUCCEEDED(g_pcDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&f))) {
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = rb;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = fp;
        from.pResource = r;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        L->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        L->Close();
        ID3D12CommandList* one = L;
        queue->ExecuteCommandLists(1, &one);
        queue->Signal(f, 1);
        if (f->GetCompletedValue() < 1) f->SetEventOnCompletion(1, nullptr);
        uint8_t* m = nullptr;
        D3D12_RANGE all{0, (SIZE_T)bytes};
        if (SUCCEEDED(rb->Map(0, &all, (void**)&m)) && m) {
            const UINT fmt = (UINT)d.Format;
            const bool rgba8 = fmt == 27 || fmt == 28 || fmt == 29 || fmt == 87 || fmt == 88 || fmt == 90 || fmt == 91;
            const UINT64 step = rowBytes / (fp.Footprint.Width ? fp.Footprint.Width : 1);  // bytes per column (blocks: per block column)
            uint64_t n = 0, lit = 0, sum[4] = {}, top[4] = {};
            for (UINT y = 0; y < rows; y += 8) {
                const uint8_t* row = m + fp.Offset + (uint64_t)y * fp.Footprint.RowPitch;
                const UINT cols = (UINT)(step ? rowBytes / step : 0);
                for (UINT x = 0; x < cols; x += 8) {
                    const uint8_t* t = row + (uint64_t)x * step;
                    n++;
                    bool any = false;
                    for (UINT64 b = 0; b < step; b++) any |= t[b] != 0;
                    lit += any;
                    if (rgba8)
                        for (int c = 0; c < 4; c++) {
                            sum[c] += t[c];
                            top[c] = t[c] > top[c] ? t[c] : top[c];
                        }
                }
            }
            D3D12_RANGE none{0, 0};
            rb->Unmap(0, &none);
            if (rgba8 && n)
                lh::log("sample: %s %p (%llux%u fmt %u): %.1f%% of sampled texels not zero; average (%llu %llu %llu, alpha %llu), "
                        "brightest (%llu %llu %llu, alpha %llu)", label, (void*)r, (unsigned long long)d.Width, d.Height, fmt,
                        100.0 * lit / n, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, top[0], top[1], top[2], top[3]);
            else
                lh::log("sample: %s %p (%llux%u fmt %u): %.1f%% of sampled texels not zero", label, (void*)r,
                        (unsigned long long)d.Width, d.Height, fmt, n ? 100.0 * lit / n : 0.0);
        }
    } else {
        lh::log("sample: %s %p - could not set up the copy", label, (void*)r);
    }
    if (f) f->Release();
    if (L) L->Release();
    if (al) al->Release();
    if (rb) rb->Release();
}

bool compose_record(ID3D12GraphicsCommandList* L, ID3D12Resource* bb, DXGI_FORMAT fmt, UINT w, UINT h,
                    ID3D12Resource* const* src, const float (*uv)[4], UINT n, UINT slot);  // present_compose.h
void present_composed(ID3D12CommandQueue* queue, ID3D12Resource* const* src, const float (*uv)[4], UINT n);
void present_frame(ID3D12CommandQueue* queue, const D3D12_COMMAND_QUEUE_DESC& qd, void* const* planeRes,
                   const RECT* const* planeRects, UINT n) {
    static const bool off = [] {
        char v[8] = {};
        return GetEnvironmentVariableA("LH_NO_PRESENT", v, sizeof(v)) && v[0] == '1';
    }();
    if (off || !queue || !n) return;
    static volatile LONG why = 0;
    if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        // Several planes, or one shown from part of itself: composed (present_compose.h).
        ID3D12Resource* src[8] = {};
        float uv[8][4];
        UINT m = 0;
        bool partial = false;
        for (UINT i = 0; i < n && i < 8; i++) {
            ID3D12Resource* r = res_real(planeRes[i]);
            if (!r) continue;
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1 ||
                present_format(d.Format) == DXGI_FORMAT_UNKNOWN) {
                static volatile LONG odd = 0;
                if (InterlockedIncrement(&odd) <= 4)
                    lh::log("present: plane %u (%llux%u, format %d) cannot be shown - left out", i, d.Width, d.Height, (int)d.Format);
                continue;
            }
            float f[4] = {0, 0, 1, 1};
            if (const RECT* rc = planeRects[i]) {
                RECT q{};
                if (!safe_read_bytes(&q, rc, sizeof(q))) q = RECT{};  // no __try here: this function has statics (C2712)
                if (q.right > q.left && q.bottom > q.top && q.left >= 0 && q.top >= 0 && (UINT64)q.right <= d.Width &&
                    (UINT)q.bottom <= d.Height) {
                    f[0] = (float)q.left / d.Width, f[1] = (float)q.top / d.Height;
                    f[2] = (float)q.right / d.Width, f[3] = (float)q.bottom / d.Height;
                    partial |= f[0] != 0 || f[1] != 0 || f[2] != 1 || f[3] != 1;
                }
            }
            src[m] = r;
            memcpy(uv[m], f, sizeof(f));
            m++;
        }
        static UINT lastCount = 0;
        if (n != lastCount) {
            lastCount = n;
            lh::log("present: the game now presents %u plane(s)", n);
            for (UINT i = 0; i < m; i++) {
                const D3D12_RESOURCE_DESC d = src[i]->GetDesc();
                lh::log("  plane %u: %llux%u, format %d, source (%.3f %.3f)-(%.3f %.3f)", i, d.Width, d.Height, (int)d.Format, uv[i][0],
                        uv[i][1], uv[i][2], uv[i][3]);
            }
        }
        if (m > 1 || partial) {
            g_presented = src[0];
            present_composed(queue, src, uv, m);
            return;
        }
    }
    ID3D12Resource* src = res_real(planeRes[0]);
    if (!src) {
        if (InterlockedIncrement(&why) <= 3) lh::log("present: plane 0 has no resource Lockhart knows (%p)", planeRes[0]);
        return;
    }
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (InterlockedIncrement(&why) <= 3) lh::log("present: PresentX on a queue of type %d - not shown", (int)qd.Type);
        return;
    }
    g_presented = src;
    D3D12_RESOURCE_DESC d = src->GetDesc();
    DXGI_FORMAT f = present_format(d.Format);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1 || f == DXGI_FORMAT_UNKNOWN) {
        if (InterlockedIncrement(&why) <= 3)
            lh::log("present: frame resource %llux%u, format %d, %u samples can't be shown yet", d.Width, d.Height,
                    (int)d.Format, d.SampleDesc.Count);
        return;
    }
    AcquireSRWLockExclusive(&g_presentLock);
    Presenter& p = g_present;
    if (!p.broken && present_setup(p, queue, d, f)) {
        UINT s = p.slot;
        if (p.fence->GetCompletedValue() < p.slotValue[s] && SUCCEEDED(p.fence->SetEventOnCompletion(p.slotValue[s], p.event)))
            WaitForSingleObject(p.event, 1000);
        ID3D12Resource* bb = nullptr;
        if (SUCCEEDED(p.alloc[s]->Reset()) && SUCCEEDED(p.list->Reset(p.alloc[s], nullptr)) &&
            SUCCEEDED(p.swap->GetBuffer(p.swap->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = bb;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            p.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{}, from{};
            dst.pResource = bb;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.pResource = src;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            p.list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            const LONG64 k = ++p.frames;
            const bool sample = k == 60 || k % 150 == 0;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            if (sample) {
                UINT64 bytes = 0;
                g_pcDevice->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
                if (!p.readback || p.readbackSize < bytes) {
                    if (p.readback) p.readback->Release();
                    p.readback = nullptr;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bd{};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = bytes;
                    bd.Height = 1;
                    bd.DepthOrArraySize = 1;
                    bd.MipLevels = 1;
                    bd.SampleDesc.Count = 1;
                    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (SUCCEEDED(g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                      nullptr, __uuidof(ID3D12Resource), (void**)&p.readback)))
                        p.readbackSize = bytes;
                }
                if (p.readback) {
                    D3D12_TEXTURE_COPY_LOCATION rb{};
                    rb.pResource = p.readback;
                    rb.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    rb.PlacedFootprint = fp;
                    p.list->CopyTextureRegion(&rb, 0, 0, 0, &from, nullptr);
                }
            }
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            p.list->ResourceBarrier(1, &b);
            p.list->Close();
            ID3D12CommandList* lists[] = {p.list};
            queue->ExecuteCommandLists(1, lists);
            HRESULT hr = p.swap->Present(0, 0);
            p.slotValue[s] = p.next;
            queue->Signal(p.fence, p.next++);
            p.slot = (s + 1) % 3;
            if (sample && p.readback) present_summary(p, d, fp, k);
            if (FAILED(hr)) {
                static volatile LONG bad = 0;
                if (InterlockedIncrement(&bad) <= 5) lh::log("present: Present failed 0x%08lX", (unsigned long)hr);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) p.broken = true;
            }
        } else {
            p.list->Close();
        }
        if (bb) bb->Release();
    }
    ReleaseSRWLockExclusive(&g_presentLock);
}

// Planes composed into the swap chain's buffer (present_compose.h), sized as the largest plane.
void present_composed(ID3D12CommandQueue* queue, ID3D12Resource* const* src, const float (*uv)[4], UINT n) {
    D3D12_RESOURCE_DESC d = src[0]->GetDesc();
    for (UINT i = 1; i < n; i++) {
        const D3D12_RESOURCE_DESC e = src[i]->GetDesc();
        if (e.Width * e.Height > d.Width * d.Height) d.Width = e.Width, d.Height = e.Height;
    }
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.MipLevels = 1;
    d.DepthOrArraySize = 1;
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
    AcquireSRWLockExclusive(&g_presentLock);
    Presenter& p = g_present;
    if (!p.broken && present_setup(p, queue, d, f)) {
        UINT s = p.slot;
        if (p.fence->GetCompletedValue() < p.slotValue[s] && SUCCEEDED(p.fence->SetEventOnCompletion(p.slotValue[s], p.event)))
            WaitForSingleObject(p.event, 1000);
        ID3D12Resource* bb = nullptr;
        if (SUCCEEDED(p.alloc[s]->Reset()) && SUCCEEDED(p.list->Reset(p.alloc[s], nullptr)) &&
            SUCCEEDED(p.swap->GetBuffer(p.swap->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = bb;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.list->ResourceBarrier(1, &b);
            const bool drawn = compose_record(p.list, bb, f, (UINT)d.Width, d.Height, src, uv, n, s);
            const LONG64 k = ++p.frames;
            const bool sample = drawn && (k == 60 || k % 150 == 0);
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (sample) {
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                p.list->ResourceBarrier(1, &b);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                const D3D12_RESOURCE_DESC bd0 = bb->GetDesc();
                UINT64 bytes = 0;
                g_pcDevice->GetCopyableFootprints(&bd0, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
                if (!p.readback || p.readbackSize < bytes) {
                    if (p.readback) p.readback->Release();
                    p.readback = nullptr;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC rbd{};
                    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    rbd.Width = bytes;
                    rbd.Height = 1;
                    rbd.DepthOrArraySize = 1;
                    rbd.MipLevels = 1;
                    rbd.SampleDesc.Count = 1;
                    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (SUCCEEDED(g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                      nullptr, __uuidof(ID3D12Resource), (void**)&p.readback)))
                        p.readbackSize = bytes;
                }
                if (p.readback) {
                    D3D12_TEXTURE_COPY_LOCATION rb{}, from{};
                    rb.pResource = p.readback;
                    rb.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    rb.PlacedFootprint = fp;
                    from.pResource = bb;
                    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    p.list->CopyTextureRegion(&rb, 0, 0, 0, &from, nullptr);
                }
            }
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            p.list->ResourceBarrier(1, &b);
            p.list->Close();
            ID3D12CommandList* lists[] = {p.list};
            queue->ExecuteCommandLists(1, lists);
            HRESULT hr = p.swap->Present(0, 0);
            p.slotValue[s] = p.next;
            queue->Signal(p.fence, p.next++);
            p.slot = (s + 1) % 3;
            if (sample && p.readback) present_summary(p, bb->GetDesc(), fp, k);
            report_removed("present (composed planes)");
            if (FAILED(hr)) {
                static volatile LONG bad = 0;
                if (InterlockedIncrement(&bad) <= 5) lh::log("present: Present failed 0x%08lX", (unsigned long)hr);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) p.broken = true;
            }
        } else {
            p.list->Close();
        }
        if (bb) bb->Release();
    }
    ReleaseSRWLockExclusive(&g_presentLock);
}
