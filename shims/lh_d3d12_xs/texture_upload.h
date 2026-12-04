// Included inside d3d12.cpp's anonymous namespace (after command_list.h, before record.h).
//
// The game's textures get their contents.
//
// A console texture is its memory: the game (or DirectStorage on its behalf) writes the texels,
// in the console's tiled layout, at the address it placed the texture at. A PC texture cannot be
// placed over that memory (the layouts differ), so CreatePlacedResourceX gives it separate GPU
// memory - which nothing filled: every texture the game sampled read zeros, and anything drawn
// with one came out black or invisible.
//
// Here (VIctory texture.rs does the same, with more machinery): every texture the game samples
// through a descriptor table is noted by the list that names it (record.h mirror_table). When the
// list is submitted, the texture's memory is sampled (64 places); when that changed since the
// texture was last uploaded, and is not all zero, the whole texture is read from the game's
// memory, detiled with its console layout (common/xtexture.h, checked against VIctory's) and
// copied into the PC texture before the game's lists run.
// Not uploaded: render targets, depth and UAV textures (the GPU writes those), and textures a
// list copied into on the GPU (the game's memory is not where their contents are then).
// Lockhart never releases a resource it made (no Release hook), so the PC resource pointers
// that key this registry are never reused.
struct TexUpload {
    ID3D12Resource* real;
    uint64_t address;     // the game's memory of the texture
    lh::xtex::Texture tex;    // its console layout
    SRWLOCK lock;         // zero (new TexUpload{}) is SRWLOCK_INIT
    uint64_t hash;        // sample hash of the memory last uploaded (0: never)
    volatile LONG gpuWritten;
    volatile LONG logged;
    // census: what the last submission that named it found, and how often it was uploaded.
    volatile LONG64 checkedAt;  // the frame (g_presents + 1) its memory was last checked in; 0 never
    volatile LONG64 nextAt;     // the first frame (g_presents + 1) it is checked again
    volatile LONG calm;         // checks in a row that found nothing new: the wait doubles with each
    volatile LONG last;  // 0 never named, 1 GPU-written, 2 nothing readable, 3 all zero, 4 unchanged, 5 uploaded, 6 upload failed
    volatile LONG uploads;
    volatile LONG dead;  // the game let go of the resource: never checked or uploaded again
    volatile LONG64 namedAt;  // the frame (g_presents + 1) a submission last named it
};
const char* const kTexLast[] = {"never named at a submission", "GPU-written (left to the GPU)", "memory not readable",
                                "memory all zero", "memory unchanged since its upload", "uploaded", "upload failed"};
// census: one line on a texture's upload state.
void tex_describe(void* p, char* out, size_t n) {
    const TexUpload* t = (const TexUpload*)p;
    if (!t) {
        snprintf(out, n, "no upload (render target, depth, UAV or not from the game's memory)");
        return;
    }
    snprintf(out, n, "game 0x%llx, %llu bytes, uploaded %ld times, last submission: %s", (unsigned long long)t->address,
             (unsigned long long)t->tex.size, (long)t->uploads, kTexLast[t->last >= 0 && t->last <= 6 ? t->last : 0]);
}
SRWLOCK g_texLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, TexUpload*> g_texByReal;
volatile LONG g_texRegistered = 0, g_texRefused = 0;
volatile LONG64 g_texUploads = 0, g_texUploadBytes = 0, g_texUnreadable = 0, g_texMismatch = 0, g_texSkippedGpu = 0, g_texNamed = 0,
                g_texZero = 0, g_texResting = 0;

// CreatePlacedResourceX: a texture in separate GPU memory, `game` the game's description.
void tex_register(ID3D12Resource* r, uint64_t address, const D3D12_RESOURCE_DESC& game) {
    if (!r || game.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
    if (game.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return;
    auto* t = new TexUpload{};
    t->real = r;
    t->address = address;
    const D3D12_RESOURCE_DESC pd = r->GetDesc();
    const UINT arr = pd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : pd.DepthOrArraySize;
    bool ok = lh::console_texture(game, t->tex) && !t->tex.planes.empty();
    for (const lh::xtex::Plane& p : t->tex.planes)
        ok = ok && p.layout.mips.size() == pd.MipLevels && p.layout.slices >= arr && p.layout.addressable();
    if (!ok) {
        LONG k = InterlockedIncrement(&g_texRefused);
        if (k <= 8 || (k & (k - 1)) == 0)
            lh::log("texture upload: no console layout for a texture (%ld so far): dim %d, %llux%ux%u, mips %u, format %d, "
                    "layout 0x%x - its contents stay empty", k, (int)game.Dimension, (unsigned long long)game.Width, game.Height,
                    game.DepthOrArraySize, game.MipLevels, (int)game.Format, (unsigned)game.Layout);
        delete t;
        return;
    }
    AcquireSRWLockExclusive(&g_texLock);
    g_texByReal[r] = t;
    ReleaseSRWLockExclusive(&g_texLock);
    InterlockedIncrement(&g_texRegistered);
}
TexUpload* tex_of(ID3D12Resource* r) {
    if (!r) return nullptr;
    AcquireSRWLockShared(&g_texLock);
    auto it = g_texByReal.find(r);
    TexUpload* t = it == g_texByReal.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_texLock);
    return t;
}
// The game released the resource of `r` (Resource_Release): no more uploads into it. The entry
// stays (lists and descriptor records may still point at it), marked dead.
void tex_retire(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&g_texLock);
    auto it = g_texByReal.find(r);
    if (it != g_texByReal.end()) {
        InterlockedExchange(&it->second->dead, 1);
        g_texByReal.erase(it);
    }
    ReleaseSRWLockExclusive(&g_texLock);
}
// record.h: a list copies into `r` on the GPU.
void tex_gpu_written(ID3D12Resource* r) {
    if (TexUpload* t = tex_of(r)) InterlockedExchange(&t->gpuWritten, 1);
}
// record.h mirror_table: list `s` names texture `t` in a table.
void note_texture(ListState* s, void* t) {
    if (t) s->textures.insert(t);
}

// Whether [at, at+n) is committed, readable memory - asked of Windows (VirtualQuery), not found
// out by touching it: a fault, even one safe_read_bytes catches, goes through Lockhart's crash
// logger first (log lines and a minidump each, about a second), and textures whose pages are not
// mapped yet were checked 64 times a submission - the game stalled on it and died (a Bink movie
// was starting, its frames in such textures).
bool mem_readable(uint64_t at, size_t n) {
    const uint64_t end = at + n;
    while (at < end) {
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery((const void*)at, &mi, sizeof(mi))) return false;
        const DWORD p = mi.Protect & 0xFF;
        if (mi.State != MEM_COMMIT || (mi.Protect & PAGE_GUARD) || p == PAGE_NOACCESS || p == PAGE_EXECUTE) return false;
        const uint64_t next = (uint64_t)mi.BaseAddress + mi.RegionSize;
        if (next <= at) return false;
        at = next;
    }
    return true;
}
// [src, src+n) copied to dst through ReadProcessMemory on this process: true only if all of it
// was readable. Neither faults (no crash logger) nor asks VirtualQuery, which walks the whole
// region around the address to size it - in the game's 24 GB reservations that cost the texture
// checks about 3 ms a call (25 ms a frame for 8 calls on a loading screen, 1.2 fps when every
// submission checked). On failure dst holds an unspecified part of the bytes.
bool read_quiet(void* dst, uint64_t src, size_t n) {
    SIZE_T got = 0;
    return src && ReadProcessMemory(GetCurrentProcess(), (const void*)src, dst, n, &got) && got == n;
}
// The game's memory at `src`: readable regions copied, the rest (a streamed texture holds memory
// for its smaller mips only, or its pages come later) zeros. False if nothing was readable.
bool read_pages(uint8_t* dst, uint64_t src, size_t n) {
    if (read_quiet(dst, src, n)) return true;  // all of it (the usual case)
    // Part of it: 64 KB runs (the console's page), a run that fails page by page (4 KB).
    bool any = false;
    const uint64_t end = src + n;
    for (uint64_t at = src; at < end;) {
        const uint64_t next = (at + 0x10000) & ~0xFFFFull;
        const size_t take = (size_t)((next < end ? next : end) - at);
        if (read_quiet(dst + (at - src), at, take)) {
            any = true;
        } else {
            for (uint64_t p = at; p < at + take;) {
                const uint64_t pn = (p + 4096) & ~4095ull;
                const size_t k = (size_t)((pn < at + take ? pn : at + take) - p);
                if (read_quiet(dst + (p - src), p, k)) any = true;
                else memset(dst + (p - src), 0, k);
                p += k;
            }
        }
        at += take;
    }
    return any;
}

// census: a texture whose memory is not readable - the first 6 such get their pages described
// (xmem) and the other resources the game placed over the same memory listed (an alias the GPU
// writes, such as a buffer a decoder fills, would show here).
void tex_investigate(void* p) {
    const TexUpload* t = (const TexUpload*)p;
    if (!t || t->last != 2) return;
    static void* seen[6];
    static volatile LONG n = 0;
    for (void* q : seen)
        if (q == p) return;
    const LONG i = InterlockedIncrement(&n) - 1;
    if (i >= 6) return;
    seen[i] = p;
    lh::log("census:           memory 0x%llx..0x%llx of this texture:", (unsigned long long)t->address,
            (unsigned long long)(t->address + t->tex.size));
    typedef void(WINAPI * DescribeFn)(const void*, uint64_t);
    if (auto describe = (DescribeFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartDescribe"))
        describe((void*)t->address, t->tex.size);
    AcquireSRWLockShared(&g_gpuLock);
    int shown = 0;
    for (auto it = g_gpuRanges.lower_bound(t->address >= (64ull << 20) ? t->address - (64ull << 20) : 0);
         it != g_gpuRanges.end() && it->first < t->address + t->tex.size && shown < 12; ++it) {
        if (it->first + it->second.size <= t->address || !it->second.res) continue;
        const D3D12_RESOURCE_DESC d = it->second.res->GetDesc();
        lh::log("census:           also over it: resource %p at game 0x%llx (%llu bytes): dim %d, %llux%u, format %d, flags 0x%x%s",
                (void*)it->second.res, (unsigned long long)it->first, (unsigned long long)it->second.size, (int)d.Dimension,
                (unsigned long long)d.Width, d.Height, (int)d.Format, (unsigned)d.Flags, it->second.res == t->real ? " (itself)" : "");
        shown++;
    }
    ReleaseSRWLockShared(&g_gpuLock);
}

// Textures up to this size are hashed whole: 64 samples of 64 bytes see 4 KB of a 4 MB glyph
// atlas (2048x2048 A8 at 0xd615a0000, uploaded once and then "unchanged" while the text drawn
// from it came out garbled) - the game rasterizes glyphs into it a few at a time.
constexpr uint64_t kWholeHash = 16ull << 20;
// Every byte of [address, +size) (unreadable pages as zeros, read_pages), 8 at a time; false if
// none is readable.
bool tex_hash_whole(const TexUpload* t, uint64_t* hash, bool* zero) {
    static thread_local std::vector<uint8_t> buf;
    const size_t size = (size_t)t->tex.size;
    buf.resize((size + 7) & ~(size_t)7);
    std::fill(buf.begin() + size, buf.end(), 0);
    if (!read_pages(buf.data(), t->address, size)) return false;
    uint64_t h = 0x9E3779B97F4A7C15ull, any = 0;
    const uint64_t* w = (const uint64_t*)buf.data();
    for (size_t i = 0, n = buf.size() / 8; i < n; i++) {
        any |= w[i];
        h = (h ^ w[i]) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    *hash = h ? h : 1;
    *zero = any == 0;
    return true;
}
// FNV-1a over 64 runs of 64 bytes spread over the memory (unmapped runs count as their own
// value); false if none is readable. Textures up to kWholeHash are hashed whole instead.
bool tex_sample(const TexUpload* t, uint64_t* hash, bool* zero) {
    const uint64_t size = t->tex.size;
    if (size <= kWholeHash) return tex_hash_whole(t, hash, zero);
    uint64_t h = 1469598103934665603ull;
    bool z = true, readable = false;
    uint8_t buf[64];
    for (int i = 0; i < 64; i++) {
        const uint64_t n = size < 64 ? size : 64;
        const uint64_t off = size > 64 ? (size - 64) * (uint64_t)i / 63 : 0;
        if (!read_quiet(buf, t->address + off, (size_t)n)) {
            h = (h ^ 0xA5u) * 1099511628211ull;  // not mapped (yet)
            continue;
        }
        readable = true;
        for (uint64_t k = 0; k < n; k++) {
            z = z && buf[k] == 0;
            h = (h ^ buf[k]) * 1099511628211ull;
        }
    }
    *hash = h ? h : 1;
    *zero = z;
    return readable;
}

// One texture's upload, recorded into `L` (an upload buffer kept in `keep` until the GPU ran it).
// False: nothing recorded.
bool tex_upload(TexUpload* t, ID3D12GraphicsCommandList* L, std::vector<ID3D12Resource*>& keep) {
    const D3D12_RESOURCE_DESC pd = t->real->GetDesc();
    const UINT mips = pd.MipLevels;
    const UINT arr = pd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : pd.DepthOrArraySize;
    const UINT planes = (UINT)t->tex.planes.size();
    const UINT subs = mips * arr * planes;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subs);
    std::vector<UINT> rows(subs);
    std::vector<UINT64> rowBytes(subs);
    UINT64 total = 0;
    g_pcDevice->GetCopyableFootprints(&pd, 0, subs, 0, fp.data(), rows.data(), rowBytes.data(), &total);
    if (!total || total == UINT64_MAX) return false;
    // Each subresource's rows must be what the console layout holds (same element size and count).
    for (UINT pl = 0; pl < planes; pl++)
        for (UINT a = 0; a < arr; a++)
            for (UINT m = 0; m < mips; m++) {
                const UINT s = m + a * mips + pl * mips * arr;
                const lh::xtex::Layout& lo = t->tex.planes[pl].layout;
                const lh::xtex::Mip& mm = lo.mips[m];
                if (rowBytes[s] != (UINT64)mm.width * lo.desc.element_bytes || rows[s] != mm.height ||
                    fp[s].Footprint.Depth != mm.depth) {
                    InterlockedIncrement64(&g_texMismatch);
                    if (InterlockedIncrement(&t->logged) == 1)
                        lh::log("texture upload: PC and console disagree on subresource %u of a %llux%u format %d texture "
                                "(PC %llu bytes x %u rows x %u, console %u x %u bytes x %u rows x %u) - not uploaded",
                                s, (unsigned long long)pd.Width, pd.Height, (int)pd.Format, (unsigned long long)rowBytes[s], rows[s],
                                fp[s].Footprint.Depth, mm.width, lo.desc.element_bytes, mm.height, mm.depth);
                    return false;
                }
            }
    std::vector<uint8_t> tiled((size_t)t->tex.size);
    if (!read_pages(tiled.data(), t->address, tiled.size())) {
        InterlockedIncrement64(&g_texUnreadable);
        return false;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* up = nullptr;
    if (FAILED(g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   __uuidof(ID3D12Resource), (void**)&up)))
        return false;
    uint8_t* dst = nullptr;
    if (FAILED(up->Map(0, nullptr, (void**)&dst))) {
        up->Release();
        return false;
    }
    for (UINT pl = 0; pl < planes; pl++)
        for (UINT a = 0; a < arr; a++)
            for (UINT m = 0; m < mips; m++) {
                const UINT s = m + a * mips + pl * mips * arr;
                const lh::xtex::Plane& p = t->tex.planes[pl];
                const size_t pitch = fp[s].Footprint.RowPitch;
                const lh::xtex::Result r = p.layout.detile(tiled.data() + p.offset, tiled.size() - (size_t)p.offset, m, a,
                                                       dst + fp[s].Offset, (size_t)(total - fp[s].Offset), pitch, pitch * rows[s]);
                if (r != lh::xtex::Ok) {
                    up->Unmap(0, nullptr);
                    up->Release();
                    InterlockedIncrement64(&g_texMismatch);
                    if (InterlockedIncrement(&t->logged) == 1)
                        lh::log("texture upload: detiling subresource %u of a %llux%u format %d texture failed (%d)", s,
                                (unsigned long long)pd.Width, pd.Height, (int)pd.Format, (int)r);
                    return false;
                }
            }
    up->Unmap(0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t->real;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;  // where Lockhart leaves every resource between lists
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    L->ResourceBarrier(1, &b);
    for (UINT s = 0; s < subs; s++) {
        D3D12_TEXTURE_COPY_LOCATION d{}, c{};
        d.pResource = t->real;
        d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        d.SubresourceIndex = s;
        c.pResource = up;
        c.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        c.PlacedFootprint = fp[s];
        L->CopyTextureRegion(&d, 0, 0, 0, &c, nullptr);
    }
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    L->ResourceBarrier(1, &b);
    keep.push_back(up);
    InterlockedIncrement64(&g_texUploads);
    InterlockedAdd64(&g_texUploadBytes, (LONG64)t->tex.size);
    return true;
}

// Queue #10: the textures the lists name, uploaded where the game's memory changed - on the
// queue, before the lists, and waited for (the upload buffers are released after).
void run_texture_uploads(QueueData* q, UINT n, void* const* lists) {
    if (!g_pcDevice) return;
    std::unordered_set<void*> all;
    for (UINT i = 0; i < n; i++) {
        ListState* s = data<ListData>(lists[i])->state;
        if (s) all.insert(s->textures.begin(), s->textures.end());
    }
    if (all.empty()) return;
    InterlockedAdd64(&g_texNamed, (LONG64)all.size());
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* L = nullptr;
    std::vector<ID3D12Resource*> keep;
    std::vector<std::pair<TexUpload*, uint64_t>> done;  // textures recorded, and the hash they get
    for (void* v : all) {
        TexUpload* t = (TexUpload*)v;
        if (t->dead) continue;
        t->namedAt = g_presents + 1;
        if (t->gpuWritten) {
            InterlockedIncrement64(&g_texSkippedGpu);
            t->last = 1;
            continue;
        }
        // Once a frame: a texture named by many submissions of a frame (the menus name the same
        // few in dozens) was sampled each time - 64 VirtualQuery calls a texture, the thread
        // that submits spent its time there (both thread samples of a run at 1.2 fps).
        // And less often while it does not change, as xcl-dev/xcl does for the memory it cannot
        // write-watch (title_textures.rs, STREAM_RECHECK_MILESTONES): every frame after a change,
        // then 2, 4 ... 64 frames apart (8 for memory still zero, which streaming fills later).
        const LONG64 frame = g_presents + 1;  // + 1: 0 is never checked
        if (frame < t->nextAt) {
            InterlockedIncrement64(&g_texResting);
            continue;
        }
        if (InterlockedExchange64(&t->checkedAt, frame) == frame) continue;
        uint64_t h = 0;
        bool zero = false;
        if (!tex_sample(t, &h, &zero)) {
            InterlockedIncrement64(&g_texUnreadable);
            t->last = 2;
            continue;
        }
        if (zero) InterlockedIncrement64(&g_texZero);
        t->last = zero ? 3 : h == t->hash ? 4 : t->last;
        {
            const bool same = zero || h == t->hash;
            // At most 8 frames apart for memory still zero or textures up to 4 MB (glyph atlases
            // and other memory the game draws into), 64 for the rest.
            const LONG cap = zero || t->tex.size <= (4ull << 20) ? 3 : 6;
            const LONG c = same ? (t->calm < cap ? t->calm + 1 : cap) : 0;
            t->calm = c;
            t->nextAt = frame + (1ll << c);
        }
        if (zero || h == t->hash) continue;  // nothing written yet / nothing new
        if (!L) {
            const D3D12_COMMAND_LIST_TYPE type = q->desc.Type;
            if (FAILED(g_pcDevice->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), (void**)&alloc)) ||
                FAILED(g_pcDevice->CreateCommandList(0, type, alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&L))) {
                lh::log("texture upload: no command list for queue type %d", (int)type);
                if (alloc) alloc->Release();
                return;
            }
        }
        AcquireSRWLockExclusive(&t->lock);
        if (h != t->hash) {
            if (tex_upload(t, L, keep)) {
                done.push_back({t, h});
                t->last = 5;
                InterlockedIncrement(&t->uploads);
            } else {
                t->last = 6;
            }
        }
        ReleaseSRWLockExclusive(&t->lock);
    }
    if (L) {
        L->Close();
        if (!done.empty()) {
            ID3D12CommandList* one = L;
            q->real->ExecuteCommandLists(1, &one);
            ID3D12Fence* f = nullptr;
            if (SUCCEEDED(g_pcDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&f))) {
                q->real->Signal(f, 1);
                if (f->GetCompletedValue() < 1) f->SetEventOnCompletion(1, nullptr);  // blocks until done
                f->Release();
            }
            for (auto& d : done) d.first->hash = d.second;
            LONG64 k = (LONG64)g_texUploads;
            static volatile LONG64 lastLog = 0;
            if (k - lastLog >= 64 || lastLog == 0) {
                lastLog = k;
                lh::log("texture upload: %lld textures uploaded (%lld MB) of %ld registered; %ld without a console layout, "
                        "%lld unreadable, %lld disagreeing, %lld skipped as GPU-written", k, (long long)(g_texUploadBytes >> 20),
                        (long)g_texRegistered, (long)g_texRefused, (long long)g_texUnreadable, (long long)g_texMismatch,
                        (long long)g_texSkippedGpu);
            }
            report_removed("texture upload");
        }
        L->Release();
        alloc->Release();
    }
    for (ID3D12Resource* r : keep) r->Release();
}

// ---- textures whose memory the game used again ------------------------------------------------
// The game streams textures through pools of its own memory and reuses the memory for the next
// texture without telling anyone - no Release (it seldom has a resource object there at all: it
// makes views at the address, #70). Each new texture got a new PC copy and the old ones stayed:
// entering the world came to 3.6 GB of textures made for views at an address and 6.5 GB of
// separate copies of placed textures, 6 GB of it in system memory the GPU read over PCIe, and
// the GPU was reset. So a texture made over the console memory of older ones (their console
// layout's bytes overlap) lets go of those it overlaps - unless a submission named one in the
// last two frames: then both are in use (the game views memory two ways) and both stay. What
// is let go is released two frames later with the game's own releases (retire_pc_resource).
struct LiveTex {
    uint64_t end;
    TexUpload* t;
    ID3D12Resource* pc;
    void* game;        // the game's resource object (ResourceData*) for a placed texture, else null
    std::string key;   // g_texAt key for a texture made for views at an address
    uint64_t pcBytes;  // its PC memory, for one made for views at an address (tex_at_sweep); else 0
    int heap;          // the pool heap it is placed in (tex_pool_place), or -1
};
// Live bytes per pool heap (tex_pool_place numbers them from 1). A placed texture keeps its heap
// alive, so a heap's memory comes back only when its last texture goes.
volatile LONG64 g_texAtLive = 0;  // PC bytes of the textures made for views at an address still alive
constexpr int kPoolHeapsMax = 4096;
constexpr UINT64 kTexPoolHeap = 256ull << 20;  // tex_pool_place (below)
volatile LONG g_texPoolHeaps = 0;
volatile LONG64 g_poolLive[kPoolHeapsMax];
void live_drop(const LiveTex& l) {
    InterlockedAdd64(&g_texAtLive, -(LONG64)l.pcBytes);
    if (l.heap > 0 && l.heap < kPoolHeapsMax) InterlockedAdd64(&g_poolLive[l.heap], -(LONG64)l.pcBytes);
}
SRWLOCK g_liveLock = SRWLOCK_INIT;
// By start address. Several at one start are kept (a texture of another size made over the same
// memory): each is let go on its own.
std::multimap<uint64_t, LiveTex>* g_live;
volatile LONG64 g_evicted = 0, g_evictedBytes = 0;
volatile LONG64 g_swept = 0, g_sweptBytes = 0;
LONG64 tex_at_live_bytes() { return g_texAtLive; }
constexpr uint64_t kLiveReach = 256ull << 20;  // no texture's console memory is larger
void retire_pc_resource(ID3D12Resource* r, uint64_t gameAddress, void* gameObject);  // d3d12.cpp
void tex_at_forget(const std::string& key, ID3D12Resource* r);                       // below
// Lets go of the live textures over [at, end) not named in the last two frames; false if one
// that was named starts exactly at `at` (then the caller keeps it, as before).
void evict_overlapping(uint64_t at, uint64_t end) {
    const LONG64 frame = g_presents + 1;
    std::vector<LiveTex> gone;
    AcquireSRWLockExclusive(&g_liveLock);
    if (!g_live) g_live = new std::multimap<uint64_t, LiveTex>;
    auto it = g_live->lower_bound(at >= kLiveReach ? at - kLiveReach : 0);
    while (it != g_live->end() && it->first < end) {
        LiveTex& l = it->second;
        const bool overlaps = l.end > at;
        const bool dead = l.t && l.t->dead;
        const bool inUse = l.t && l.t->namedAt + 8 >= frame;
        if (dead) {
            live_drop(l);
            it = g_live->erase(it);
            continue;
        }
        if (overlaps && !inUse) {
            gone.push_back(std::move(l));
            it = g_live->erase(it);
            continue;
        }
        ++it;
    }
    ReleaseSRWLockExclusive(&g_liveLock);
    for (LiveTex& l : gone) {
        live_drop(l);
        InterlockedIncrement64(&g_evicted);
        InterlockedAdd64(&g_evictedBytes, (LONG64)(l.end - (l.t ? l.t->address : l.end)));
        if (!l.key.empty()) tex_at_forget(l.key, l.pc);
        retire_pc_resource(l.pc, l.t ? l.t->address : 0, l.game);
    }
}
void live_add(uint64_t at, TexUpload* t, ID3D12Resource* pc, void* game, const std::string& key, uint64_t pcBytes, int heap) {
    if (!t || !t->tex.size) return;
    t->namedAt = g_presents + 1;  // a new texture counts as in use for its first frames
    if (key.empty()) pcBytes = 0, heap = -1;
    AcquireSRWLockExclusive(&g_liveLock);
    if (!g_live) g_live = new std::multimap<uint64_t, LiveTex>;
    g_live->emplace(at, LiveTex{at + t->tex.size, t, pc, game, key, pcBytes, heap});
    ReleaseSRWLockExclusive(&g_liveLock);
    InterlockedAdd64(&g_texAtLive, (LONG64)pcBytes);
    if (heap > 0 && heap < kPoolHeapsMax) InterlockedAdd64(&g_poolLive[heap], (LONG64)pcBytes);
}
// ---- textures the GPU has not used for a while ---------------------------------------------------
// The 19:02 run made 47,900 textures for views at an address (7 GB) and kept every one: once the
// GPU's memory was full they went to system memory, RAM ran out (24.7 GB, 614 MB free) and the
// GPU was reset. Every crash in the world so far came as RAM ran out. These textures are copies:
// the game's memory still holds what they hold. So past a budget, the ones no submission named in
// the last second are let go, least recently named first; their views turn into null views and
// are made again (texture and view, rebuild_record) the next time a table names them.
// Budget: LH_TEXAT_MB (default 1536 MB), halved below 3 GB of free RAM and quartered below 1.5 GB.
uint64_t tex_at_budget() {
    static const uint64_t base = [] {
        char v[16] = {};
        uint64_t mb = GetEnvironmentVariableA("LH_TEXAT_MB", v, sizeof(v)) ? strtoull(v, nullptr, 10) : 0;
        if (!mb) mb = 1536;
        lh::log("textures: made for views at an address are kept to %llu MB (LH_TEXAT_MB), less when RAM runs low",
                (unsigned long long)mb);
        return mb << 20;
    }();
    MEMORYSTATUSEX m{sizeof(m)};
    GlobalMemoryStatusEx(&m);
    if (m.ullAvailPhys < (1536ull << 20)) return base / 4;
    if (m.ullAvailPhys < (3ull << 30)) return base / 2;
    return base;
}
void tex_at_sweep() {
    static volatile LONG64 lastSweep = 0;
    const LONG64 frame = g_presents + 1;
    if (frame - lastSweep < 30) return;  // twice a second at 60, once at 30
    lastSweep = frame;
    const uint64_t budget = tex_at_budget();
    // Heaps still held (each 256 MB) against what lives in them: a sweep also runs when much of
    // the heaps' memory holds nothing live (the compaction below).
    uint64_t held = 0;
    for (int h = 1; h <= g_texPoolHeaps && h < kPoolHeapsMax; h++)
        if (g_poolLive[h] > 0 || h == g_texPoolHeaps) held += kTexPoolHeap;
    if ((uint64_t)g_texAtLive <= budget && held <= (uint64_t)g_texAtLive * 2 + (512ull << 20)) return;
    const uint64_t goal = budget - budget / 8;
    std::vector<LiveTex> gone;
    AcquireSRWLockExclusive(&g_liveLock);
    if (g_live) {
        std::vector<std::pair<LONG64, std::multimap<uint64_t, LiveTex>::iterator>> old;
        for (auto it = g_live->begin(); it != g_live->end(); ++it)
            if (!it->second.key.empty() && it->second.t && it->second.t->namedAt + 30 < frame)
                old.push_back({it->second.t->namedAt, it});
        std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        uint64_t live = (uint64_t)g_texAtLive;
        for (auto& o : old) {
            if (live <= goal) break;
            live -= o.second->second.pcBytes;
            gone.push_back(std::move(o.second->second));
            g_live->erase(o.second);
        }
        // A pool heap is held by its last textures: one older heap at most a quarter used gives
        // up the rest of them, used or not (at most 64 MB a sweep), so its 256 MB come back. Those
        // in use are made again at once, in the newest heap (a null view for a draw or two).
        const LONG cur = g_texPoolHeaps;
        int pick = -1;
        for (int h = 1; h < cur && h < kPoolHeapsMax; h++)
            if (g_poolLive[h] > 0 && (uint64_t)g_poolLive[h] <= kTexPoolHeap / 4 &&
                (pick < 0 || g_poolLive[h] < g_poolLive[pick]))
                pick = h;
        if (pick > 0) {
            uint64_t moved = 0;
            for (auto it = g_live->begin(); it != g_live->end() && moved < (64ull << 20);) {
                if (it->second.heap == pick && !it->second.key.empty()) {
                    moved += it->second.pcBytes;
                    gone.push_back(std::move(it->second));
                    it = g_live->erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_liveLock);
    uint64_t bytes = 0;
    for (LiveTex& l : gone) {
        bytes += l.pcBytes;
        live_drop(l);
        tex_at_forget(l.key, l.pc);
        retire_pc_resource(l.pc, l.t ? l.t->address : 0, nullptr);
    }
    InterlockedAdd64(&g_swept, (LONG64)gone.size());
    InterlockedAdd64(&g_sweptBytes, (LONG64)bytes);
    static volatile LONG shown = 0;
    if (!gone.empty() && (InterlockedIncrement(&shown) <= 10 || shown % 50 == 0))
        lh::log("textures: let go of %zu not used for a while or moved out of a mostly empty heap (%llu MB); %lld MB still "
                "made for views at an address (budget %llu MB) in %llu MB of pool heaps; %lld let go so far, %lld views made "
                "again",
                gone.size(), (unsigned long long)(bytes >> 20), (long long)(g_texAtLive >> 20),
                (unsigned long long)(budget >> 20), (unsigned long long)(held >> 20), (long long)g_swept, (long long)g_rebuilt);
}
uint64_t console_bytes(const D3D12_RESOURCE_DESC& game) {
    lh::xtex::Texture x;
    return lh::console_texture(game, x) ? x.size : 0;
}

// device #70 (SRV at an address): a texture view of memory that holds no PC texture - memory in
// no resource (the game's small default textures: 1x1 views at 4 KB steps), or inside a buffer
// (a pool the game places textures in). It gets its own PC texture, made once per (address,
// description), whose contents come from that memory like any placed texture's (tex_register).
SRWLOCK g_texAtLock = SRWLOCK_INIT;
std::map<std::string, ID3D12Resource*> g_texAt;
volatile LONG g_texAtMade = 0;
volatile LONG64 g_texAtBytes = 0;

// Where those textures live: 256 MB heaps they are placed in one after another, at 4 KB
// alignment where the driver allows it (small textures), 64 KB otherwise. A committed resource
// each was a kernel allocation of at least 64 KB: entering the story the game's loader thread
// made 40,000 of them (thread sample: inside CreateCommittedResource, 7-9 fps) and the GPU's
// memory ran out (0x8007000E, the game asserted). Never freed, like the committed ones were.
SRWLOCK g_texPoolLock = SRWLOCK_INIT;
ID3D12Heap* g_texPoolHeap = nullptr;
UINT64 g_texPoolUsed = 0;
// A PC texture for `pc` in the pool; null when it does not fit there (the caller commits one).
ID3D12Resource* tex_pool_place(D3D12_RESOURCE_DESC pc, UINT64* bytes, HRESULT* why, int* heapId) {
    *why = S_OK;
    *heapId = -1;
    if (pc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return nullptr;
    if (pc.SampleDesc.Count > 1) return nullptr;
    pc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    D3D12_RESOURCE_ALLOCATION_INFO info = g_pcDevice->GetResourceAllocationInfo(0, 1, &pc);
    if (info.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
        pc.Alignment = 0;
        info = g_pcDevice->GetResourceAllocationInfo(0, 1, &pc);
    }
    if (info.SizeInBytes == UINT64_MAX || !info.SizeInBytes || info.SizeInBytes > kTexPoolHeap / 4) return nullptr;
    const UINT64 align = info.Alignment ? info.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    AcquireSRWLockExclusive(&g_texPoolLock);
    UINT64 at = (g_texPoolUsed + align - 1) & ~(align - 1);
    if (!g_texPoolHeap || at + info.SizeInBytes > kTexPoolHeap) {
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = kTexPoolHeap;
        hd.Properties = copy_heap(kTexPoolHeap, false);  // system memory once the GPU's budget is used up
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        ID3D12Heap* heap = nullptr;
        const HRESULT hr = g_pcDevice->CreateHeap(&hd, __uuidof(ID3D12Heap), (void**)&heap);
        const LONG n = InterlockedIncrement(&g_texPoolHeaps);
        lh::log("texture at address: pool heap %ld (%llu MB, %s) -> 0x%08lX", n, (unsigned long long)(kTexPoolHeap >> 20),
                hd.Properties.Type == D3D12_HEAP_TYPE_CUSTOM ? "system memory - no room left on the GPU" : "on the GPU",
                (unsigned long)hr);
        if (FAILED(hr)) {
            ReleaseSRWLockExclusive(&g_texPoolLock);
            *why = hr;
            return nullptr;
        }
        if (g_texPoolHeap) g_texPoolHeap->Release();  // the textures placed in it keep it alive
        g_texPoolHeap = heap;
        g_texPoolUsed = 0;
        at = 0;
    }
    ID3D12Resource* r = nullptr;
    const HRESULT hr = g_pcDevice->CreatePlacedResource(g_texPoolHeap, at, &pc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        __uuidof(ID3D12Resource), (void**)&r);
    if (SUCCEEDED(hr)) {
        g_texPoolUsed = at + info.SizeInBytes;
        *heapId = g_texPoolHeaps;  // the heap just used is the newest
    }
    ReleaseSRWLockExclusive(&g_texPoolLock);
    if (FAILED(hr)) {
        *why = hr;
        return nullptr;
    }
    *bytes = info.SizeInBytes;
    return r;
}
ID3D12Resource* tex_at_address(uint64_t address, const D3D12_RESOURCE_DESC& game) {
    if (!g_pcDevice || game.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || game.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)
        return nullptr;
    char key[160];
    snprintf(key, sizeof(key), "%llx/%d/%llu/%u/%u/%u/%d/%d/%x/%u", (unsigned long long)address, (int)game.Dimension,
             (unsigned long long)game.Width, game.Height, game.DepthOrArraySize, game.MipLevels, (int)game.Format, (int)game.Layout,
             (unsigned)game.Flags, game.SampleDesc.Count);
    AcquireSRWLockShared(&g_texAtLock);
    auto it = g_texAt.find(key);
    ID3D12Resource* found = it == g_texAt.end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_texAtLock);
    if (found) return found;
    if (const uint64_t bytes = console_bytes(game)) evict_overlapping(address, address + bytes);
    D3D12_RESOURCE_DESC pc = game;
    pc.Alignment = 0;
    pc.Flags = (D3D12_RESOURCE_FLAGS)(pc.Flags & 0x7F & ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    host_texture_desc(pc);
    pc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    UINT64 bytes = 0;
    HRESULT hr = S_OK;
    int heapId = -1;
    ID3D12Resource* r = tex_pool_place(pc, &bytes, &hr, &heapId);
    if (!r && SUCCEEDED(hr)) {
        const bool gpuOnly = (pc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
        D3D12_HEAP_PROPERTIES hp = copy_heap(g_pcDevice->GetResourceAllocationInfo(0, 1, &pc).SizeInBytes, gpuOnly);
        hr = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 __uuidof(ID3D12Resource), (void**)&r);
        if (SUCCEEDED(hr)) bytes = g_pcDevice->GetResourceAllocationInfo(0, 1, &pc).SizeInBytes;
    }
    const LONG k = InterlockedIncrement(&g_texAtMade);
    const LONG64 total = SUCCEEDED(hr) ? InterlockedAdd64(&g_texAtBytes, (LONG64)bytes) : (LONG64)g_texAtBytes;
    static volatile LONG failures = 0;
    if (k <= 12 || (k & (k - 1)) == 0 || (FAILED(hr) && InterlockedIncrement(&failures) <= 12))
        lh::log("texture at address 0x%llx (dim %d, %llux%ux%u, mips %u, format %d, layout 0x%x): its own PC texture (%ld so far, "
                "%lld MB of GPU memory) -> 0x%08lX",
                (unsigned long long)address, (int)game.Dimension, (unsigned long long)game.Width, game.Height, game.DepthOrArraySize,
                game.MipLevels, (int)game.Format, (unsigned)game.Layout, k, (long long)(total >> 20), (unsigned long)hr);
    if (FAILED(hr) || !r) return nullptr;
    tex_register(r, address, game);
    AcquireSRWLockExclusive(&g_texAtLock);
    auto ins = g_texAt.emplace(key, r);
    const bool lost = !ins.second;  // another thread made it first
    ID3D12Resource* mine = r;
    if (lost) r = ins.first->second;
    ReleaseSRWLockExclusive(&g_texAtLock);
    if (lost) {
        tex_retire(mine);  // registered above: no upload may go into it
        mine->Release();
    } else {
        live_add(address, tex_of(r), r, nullptr, key, bytes, heapId);
    }
    return r;
}
// A texture made for views at an address leaves the cache once its memory holds another texture.
void tex_at_forget(const std::string& key, ID3D12Resource* r) {
    AcquireSRWLockExclusive(&g_texAtLock);
    auto it = g_texAt.find(key);
    if (it != g_texAt.end() && it->second == r) g_texAt.erase(it);
    ReleaseSRWLockExclusive(&g_texAtLock);
}
