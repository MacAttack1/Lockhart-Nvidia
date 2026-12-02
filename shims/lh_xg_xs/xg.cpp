// lh_xg_xs - replacement for xg_xs.dll, the Xbox "XG" texture layout library.
//
// XGSuggestSwizzleMode(desc, flags, &layout) -> HRESULT
//   From game+0x144eccaa9: the game builds a D3D12_RESOURCE_DESC and passes &desc.Layout as the
//   output; when it picks a mode itself it stores 0x100 | mode there (0x102, 0x10A seen), and it
//   asks XG only when its own choice is "auto" (0xFF). Lockhart answers 0x100 | 0: swizzle mode 0
//   is AMD's ADDR_SW_LINEAR, so textures the game lays out itself are plain row-major - the easiest
//   layout to hand to a PC GPU. The D3D12 layer turns any 0x1xx layout into the PC default.
#include "stub_runtime.h"
#include "probe.h"
#include <d3d12.h>
#include <cstring>

LH_EXPORT(lh_XGSuggestSwizzleMode, "XGSuggestSwizzleMode")
extern "C" long lh_XGSuggestSwizzleMode(const void* desc, uint32_t flags, uint32_t* layout) {
    if (layout) *layout = 0x100;  // linear
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 5) lh::log("XGSuggestSwizzleMode(flags 0x%x) -> linear (0x100)", flags);
    (void)desc;
    return 0;  // S_OK
}

// ---------------------------------------------------------------------------------------------
// XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, XGTextureAddressComputer** out)
//
// From game+0x1416f7100 (texture upload): the game creates a computer for a texture's desc, then
// for every subresource calls method slot 8 -
//   CopyIntoSubresource(void* textureMemory, UINT plane, UINT subresource, const void* src,
//                       UINT srcRowPitch, UINT srcDepthPitch)
// - and finally slot 1 (Release). Slots 2 (GetResourceLayout), 9 (CopyFromSubresource) and
// 10 (GetResourceTiling) are below. So the computer decides how texels are laid out in the game's
// texture memory. Lockhart's layout is the PC "copyable footprint" layout of the same texture
// (linear rows, 256-byte aligned pitch, subresources one after another), computed by the D3D12
// layer (d3d12_xs.dll!LockhartFootprints). That is exactly what a PC copy from memory into a
// texture expects, so the D3D12 layer can upload the memory as-is. The D3D12 layer also sizes
// the game's texture allocations (#25) to fit this layout.
// Other methods are probes: if the game calls one, the next message box says which.

namespace {
struct Computer {
    D3D12_RESOURCE_DESC desc;
    volatile LONG refs;
};
typedef BOOL(WINAPI* FootprintsFn)(const D3D12_RESOURCE_DESC*, UINT, UINT, D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*,
                                   UINT64*, UINT64*);
FootprintsFn footprints() {
    static auto f = (FootprintsFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "LockhartFootprints");
    return f;
}
Computer* comp(void* self) { return (Computer*)lh::probe_data(self); }

ULONG WINAPI Comp_AddRef(void* self) { return (ULONG)InterlockedIncrement(&comp(self)->refs); }
ULONG WINAPI Comp_Release(void* self) {
    LONG r = InterlockedDecrement(&comp(self)->refs);
    if (r == 0) VirtualFree(self, 0, MEM_RELEASE);  // probe objects come from VirtualAlloc
    return (ULONG)r;
}
long WINAPI Comp_CopyIntoSubresource(void* self, void* dst, UINT plane, UINT sub, const void* src, UINT srcRowPitch,
                                     UINT srcDepthPitch) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowSize = 0;
    if (!dst || !src || !footprints() || !footprints()(&comp(self)->desc, sub, 1, &fp, &rows, &rowSize, nullptr)) {
        lh::log("XG CopyIntoSubresource(sub %u): no layout for this texture - skipped", sub);
        return 0x80004005;  // E_FAIL
    }
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 10)
        lh::log("XG CopyIntoSubresource(sub %u, plane %u): %ux%ux%u, format %d, %u rows of %llu bytes at +0x%llx (pitch %u; src pitch %u/%u)",
                sub, plane, fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.Depth, (int)fp.Footprint.Format, rows,
                rowSize, fp.Offset, fp.Footprint.RowPitch, srcRowPitch, srcDepthPitch);
    size_t copy = (size_t)rowSize;
    if (srcRowPitch && srcRowPitch < copy) copy = srcRowPitch;
    uint8_t* d = (uint8_t*)dst + fp.Offset;
    const uint8_t* s = (const uint8_t*)src;
    for (UINT z = 0; z < fp.Footprint.Depth; z++)
        for (UINT y = 0; y < rows; y++)
            memcpy(d + ((size_t)z * rows + y) * fp.Footprint.RowPitch, s + (size_t)z * srcDepthPitch + (size_t)y * srcRowPitch,
                   copy);
    return 0;  // S_OK
}
// Slot 9 - CopyFromSubresource(void* dst, UINT plane, UINT subresource, UINT sample,
// const void* textureMemory, UINT dstRowPitch, UINT dstDepthPitch): the inverse of slot 8.
long WINAPI Comp_CopyFromSubresource(void* self, void* dst, UINT plane, UINT sub, UINT sample, const void* src,
                                     UINT dstRowPitch, UINT dstDepthPitch) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowSize = 0;
    if (!dst || !src || !footprints() || !footprints()(&comp(self)->desc, sub, 1, &fp, &rows, &rowSize, nullptr)) {
        lh::log("XG CopyFromSubresource(sub %u): no layout for this texture - skipped", sub);
        return 0x80004005;  // E_FAIL
    }
    (void)plane;
    (void)sample;
    size_t copy = (size_t)rowSize;
    if (dstRowPitch && dstRowPitch < copy) copy = dstRowPitch;
    const uint8_t* s = (const uint8_t*)src + fp.Offset;
    uint8_t* d = (uint8_t*)dst;
    for (UINT z = 0; z < fp.Footprint.Depth; z++)
        for (UINT y = 0; y < rows; y++)
            memcpy(d + (size_t)z * dstDepthPitch + (size_t)y * dstRowPitch,
                   s + ((size_t)z * rows + y) * fp.Footprint.RowPitch, copy);
    return 0;
}

// Slot 2 - GetResourceLayout(XG_RESOURCE_LAYOUT* out), 0x1b40 bytes: size, alignment, mip count,
// plane count, 4 planes of 0x6c8 bytes (usage, size, slice size, offset, alignment, element
// bytes, standard / tail mip counts, then 15 mips of 0x70 bytes: size, offset, slice size,
// pitch in texels, pitch in bytes, alignment, padded size, size in elements, size in texels,
// depth or array size, samples, swizzle mode, ...), dimension. Layout as in VIctory's xg
// module (the game reads mip offset, size, slice size and pitch). Filled from Lockhart's own
// linear layout: one plane, no tail mips, every mip at its PC copyable-footprint place.
struct XgMip {
    UINT64 size, offset, sliceSize;
    UINT pitchTexels, pitchBytes, alignment;
    UINT padded[3], elements[2], texels[2];
    UINT depthOrArray, samples, swizzle;
    UINT64 bankRotation[2];
    UINT sliceDepth, inTail, tailPosition;
};
struct XgPlane {
    UINT usage;
    UINT64 size, sliceSize, offset, alignment;
    UINT elementBytes, standardMips, tailMips;
    XgMip mips[15];
};
struct XgLayout {
    UINT64 size, alignment;
    UINT mips, planes;
    XgPlane plane[4];
    UINT dimension;
};
static_assert(sizeof(XgMip) == 0x70 && sizeof(XgPlane) == 0x6c8 && sizeof(XgLayout) == 0x1b40, "XG layout shape");

long WINAPI Comp_GetResourceLayout(void* self, XgLayout* out) {
    if (!out) return 0x80070057;  // E_INVALIDARG
    memset(out, 0, sizeof(*out));
    const D3D12_RESOURCE_DESC& d = comp(self)->desc;
    UINT mips = d.MipLevels;
    if (!mips) {
        UINT64 m = d.Width > d.Height ? d.Width : d.Height;
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize > m) m = d.DepthOrArraySize;
        while (m) { mips++; m >>= 1; }
    }
    if (mips > 15) mips = 15;
    const bool is3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT slices = is3d ? 1 : (d.DepthOrArraySize ? d.DepthOrArraySize : 1);
    UINT64 total = 0;
    if (!footprints() || !footprints()(&d, 0, 1, nullptr, nullptr, nullptr, &total) || !total) {
        lh::log("XG GetResourceLayout: no layout for this texture");
        return 0x80004005;
    }
    footprints()(&d, 0, mips * slices, nullptr, nullptr, nullptr, &total);
    UINT64 sliceSize = total;
    if (slices > 1) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT second{};
        if (footprints()(&d, mips, 1, &second, nullptr, nullptr, nullptr)) sliceSize = second.Offset;
    }
    out->size = (total + 0xFFFF) & ~0xFFFFull;
    out->alignment = 0x10000;
    out->mips = mips;
    out->planes = 1;
    out->dimension = (UINT)d.Dimension;
    XgPlane& p = out->plane[0];
    p.usage = 1;
    p.size = total;
    p.sliceSize = sliceSize;
    p.alignment = 0x10000;
    p.standardMips = mips;
    for (UINT i = 0; i < mips; i++) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 rowSize = 0;
        if (!footprints()(&d, i, 1, &fp, &rows, &rowSize, nullptr) || !rows) break;
        UINT texW = (UINT)((d.Width >> i) ? (d.Width >> i) : 1), texH = (d.Height >> i) ? (d.Height >> i) : 1;
        UINT block = fp.Footprint.Height / rows ? fp.Footprint.Height / rows : 1;  // 4 for block-compressed
        UINT elemW = (fp.Footprint.Width + block - 1) / block;
        UINT elemBytes = elemW ? (UINT)(rowSize / elemW) : 0;
        if (!p.elementBytes) p.elementBytes = elemBytes;
        XgMip& m = p.mips[i];
        m.offset = fp.Offset;
        m.pitchBytes = fp.Footprint.RowPitch;
        m.pitchTexels = elemBytes ? fp.Footprint.RowPitch / elemBytes * block : 0;
        m.sliceSize = (UINT64)fp.Footprint.RowPitch * rows;
        m.size = m.sliceSize * fp.Footprint.Depth;
        m.alignment = 512;
        m.padded[0] = elemBytes ? fp.Footprint.RowPitch / elemBytes : elemW;
        m.padded[1] = rows;
        m.padded[2] = is3d ? fp.Footprint.Depth : slices;
        m.elements[0] = elemW;
        m.elements[1] = rows;
        m.texels[0] = texW;
        m.texels[1] = texH;
        m.depthOrArray = is3d ? fp.Footprint.Depth : slices;
        m.samples = d.SampleDesc.Count ? d.SampleDesc.Count : 1;
        m.sliceDepth = 1;
    }
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 5)
        lh::log("XG GetResourceLayout(%llux%u, format %d, %u mips, %u slices) -> %llu bytes (Lockhart linear layout)",
                d.Width, d.Height, (int)d.Format, mips, slices, total);
    return 0;
}

// Slot 10 - GetResourceTiling(UINT* totalTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE*
// shape, UINT* count (in: room, out: written), UINT firstSubresource, D3D12_SUBRESOURCE_TILING*
// tilings), D3D12's GetResourceTiling for this texture. The game (game+0x3441f0) asks with room
// for 16 entries, ignores the HRESULT and builds its sparse-texture table from slice 0's
// standard mips. Answered by the PC driver; if it can't, the whole texture is one packed tail.
typedef BOOL(WINAPI* TilingFn)(const D3D12_RESOURCE_DESC*, UINT*, D3D12_PACKED_MIP_INFO*, D3D12_TILE_SHAPE*, UINT*, UINT,
                               D3D12_SUBRESOURCE_TILING*);
long WINAPI Comp_GetResourceTiling(void* self, UINT* tiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
                                   UINT* count, UINT first, D3D12_SUBRESOURCE_TILING* tilings) {
    static auto f = (TilingFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "LockhartResourceTiling");
    const D3D12_RESOURCE_DESC& desc = comp(self)->desc;
    UINT room = count ? *count : 0;
    if (f && f(&desc, tiles, packed, shape, count, first, tilings)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 10)
            lh::log("XG GetResourceTiling(%llux%u, format %d, %u mips): %u tiles, %u standard + %u packed mips, tile %ux%ux%u, %u entries",
                    desc.Width, desc.Height, (int)desc.Format, (unsigned)desc.MipLevels, tiles ? *tiles : 0,
                    packed ? packed->NumStandardMips : 0, packed ? packed->NumPackedMips : 0,
                    shape ? shape->WidthInTexels : 0, shape ? shape->HeightInTexels : 0, shape ? shape->DepthInTexels : 0,
                    count ? *count : 0);
        return 0;
    }
    UINT64 total = 0;
    if (footprints()) footprints()(&desc, 0, 1, nullptr, nullptr, nullptr, &total);
    UINT allTiles = (UINT)((total + 0xFFFF) / 0x10000);
    if (tiles) *tiles = allTiles;
    if (packed) *packed = {0, (UINT8)desc.MipLevels, allTiles, 0};
    if (shape) *shape = {0, 0, 0};
    if (count) *count = 0;
    (void)room;
    (void)tilings;
    return 0;
}
void** computer_vt() {
    static void** vt = [] {
        void** v = lh::probe_vtable_copy();
        v[0] = (void*)&Comp_AddRef;
        v[1] = (void*)&Comp_Release;
        v[8] = (void*)&Comp_CopyIntoSubresource;
        v[2] = (void*)&Comp_GetResourceLayout;
        v[9] = (void*)&Comp_CopyFromSubresource;
        v[10] = (void*)&Comp_GetResourceTiling;
        return v;
    }();
    return vt;
}
}  // namespace

LH_EXPORT(lh_XGCreateTextureComputer, "XGCreateTextureComputer")
extern "C" long lh_XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, void** out) {
    if (!desc || !out) return 0x80004003;  // E_POINTER
    void* obj = lh::make_probe_object("XGTextureAddressComputer", computer_vt(), sizeof(Computer));
    if (!obj) return 0x8007000E;
    comp(obj)->desc = *desc;
    comp(obj)->refs = 1;
    *out = obj;
    return 0;
}
