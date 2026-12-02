// lh_xg_xs - replacement for xg_xs.dll, the Xbox "XG" texture layout library.
//
// Every texture is laid out as the console lays it out (common/xtexture.h, a port of VIctory's
// layout code, which follows AMD's addrlib for GFX10.3): the game fills texture memory through
// these computers, streams pack data that is already in that layout into the same memory, and
// sizes everything with d3d12_xs's #25 GetResourceAllocationInfo, which uses the same layouts
// (common/xtexture_d3d.h). The methods follow VIctory's crates/victory-hle/src/modules/xg.rs.
//
// XGSuggestSwizzleMode(desc, flags, &layout) -> HRESULT
//   From game+0x144eccaa9: the game builds a D3D12_RESOURCE_DESC and passes &desc.Layout as the
//   output; when it picks a mode itself it stores 0x100 | mode there (0x102, 0x10A seen), and it
//   asks XG only when its own choice is "auto". The answer is the library's pick for the
//   dimension and flags (xtex::layout_swizzle), in layout encoding (0x100 | mode).
//
// XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, XGTextureAddressComputer** out)
//   From game+0x1416f7100 (texture upload) and others. Slots (VIctory's table):
//    0 AddRef  1 Release  2 GetResourceLayout  3 GetResourceSizeBytes  4 GetResourceBaseAlignmentBytes
//    5 GetMipLevelOffsetBytes  6 GetTexelElementOffsetBytes  7 GetTexelCoordinate (probe)
//    8 CopyIntoSubresource  9 CopyFromSubresource  10 GetResourceTiling
//   11 GetTextureViewDescriptor  12 IsTiledResource  13 GetSwizzlePatternInfo
//   Other slots stay probes: if the game calls one, the log says which.
#include "stub_runtime.h"
#include "probe.h"
#include "../../common/xtexture_d3d.h"
#include <d3d12.h>
#include <cstring>

namespace {
constexpr long kOk = 0, kInvalidArg = 0x80070057, kNotImpl = 0x80004001, kFail = 0x80004005, kPointer = 0x80004003;

const char* dim_name(UINT d) { return d == 2 ? "1D" : d == 3 ? "2D" : d == 4 ? "3D" : "?"; }
}  // namespace

LH_EXPORT(lh_XGSuggestSwizzleMode, "XGSuggestSwizzleMode")
extern "C" long lh_XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC* desc, uint32_t flags, uint32_t* layout) {
    if (!desc || !layout) return kInvalidArg;
    lh::xtex::Dimension dim;
    if (!lh::console_dimension((UINT)desc->Dimension, dim)) return kInvalidArg;
    // A 64 KB layout asked for keeps its meaning (reserved / standard 64 KB tiles); anything
    // else gets the library's pick.
    const uint32_t asked = (uint32_t)desc->Layout;
    const uint32_t l = (asked == lh::xtex::LAYOUT_64KB_UNDEFINED || asked == lh::xtex::LAYOUT_64KB_STANDARD) ? asked : 0;
    const int mode = lh::xtex::layout_swizzle(dim, l, (uint32_t)desc->Flags);
    static volatile LONG n = 0;
    if (mode < 0) {
        if (InterlockedIncrement(&n) <= 20)
            lh::log("XGSuggestSwizzleMode(%s %llux%u, format %d, flags 0x%x): no mode -> E_NOTIMPL", dim_name((UINT)desc->Dimension),
                    desc->Width, desc->Height, (int)desc->Format, (unsigned)desc->Flags);
        return kNotImpl;
    }
    *layout = 0x100 | (uint32_t)mode;
    if (InterlockedIncrement(&n) <= 20)
        lh::log("XGSuggestSwizzleMode(%s %llux%u, format %d, resource flags 0x%x, flags 0x%x) -> 0x%x (%s)", dim_name((UINT)desc->Dimension),
                desc->Width, desc->Height, (int)desc->Format, (unsigned)desc->Flags, flags, *layout, lh::xtex::sw_name((uint32_t)mode));
    return kOk;
}

namespace {
using lh::xtex::Layout;
using lh::xtex::Mip;

struct State {
    lh::xtex::Texture tex;
    UINT mips;
    bool tiled;  // made for a reserved resource (64KB_UNDEFINED_SWIZZLE)
};
struct Computer {
    D3D12_RESOURCE_DESC desc;
    volatile LONG refs;
    State* st;
};
Computer* comp(void* self) { return (Computer*)lh::probe_data(self); }
State& st(void* self) { return *comp(self)->st; }

ULONG WINAPI Comp_AddRef(void* self) { return (ULONG)InterlockedIncrement(&comp(self)->refs); }
ULONG WINAPI Comp_Release(void* self) {
    LONG r = InterlockedDecrement(&comp(self)->refs);
    if (r == 0) {
        delete comp(self)->st;
        VirtualFree(self, 0, MEM_RELEASE);  // probe objects come from VirtualAlloc
    }
    return (ULONG)r;
}

// Slot 2 - GetResourceLayout(XG_RESOURCE_LAYOUT* out), 0x1b40 bytes: size, alignment, mip count,
// plane count, 4 planes of 0x6c8 bytes (usage, size, slice size, offset, alignment, element
// bytes, standard / tail mip counts, then 15 mips of 0x70 bytes), dimension. The game reads mip
// offset, size, slice size and pitch.
struct XgMip {
    UINT64 size, offset, sliceSize;
    UINT pitchTexels, pitchBytes, alignment;
    UINT padded[3], elements[2], texels[2];
    UINT depthOrArray, samples, swizzle;
    UINT64 bankRotation[2];
    UINT sliceDepth, inTail, tailPosition;  // tail position: x bits 0-10, y 11-21 (3D tails)
};
struct XgPlane {
    UINT usage;  // 1 data, 7 depth, 8 stencil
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

XgMip mip_out(const D3D12_RESOURCE_DESC& desc, const Layout& l, size_t i) {
    const Mip& m = l.mips[i];
    const UINT64 bpe = l.desc.element_bytes;
    const UINT block = l.desc.block;
    const bool three_d = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT array = desc.DepthOrArraySize ? desc.DepthOrArraySize : 1;
    XgMip out{};
    out.pitchTexels = m.pitch * block;
    out.pitchBytes = m.pitch * l.desc.element_bytes;
    out.padded[0] = m.pitch;
    out.padded[1] = m.rows;
    out.padded[2] = three_d ? m.depth_pitch : array;
    out.elements[0] = m.width;
    out.elements[1] = m.height;
    out.texels[0] = (UINT)((desc.Width >> i) ? (desc.Width >> i) : 1);
    out.texels[1] = (desc.Height >> i) ? (desc.Height >> i) : 1;
    out.depthOrArray = three_d ? m.depth : array;
    out.samples = l.desc.samples;
    out.sliceDepth = l.block[2];
    out.swizzle = l.desc.swizzle;  // tail mips too: the tail sits in one block of the surface's mode
    const UINT64 slice = (UINT64)m.pitch * m.rows * bpe;
    const UINT64 depth = three_d ? m.depth_pitch : 1;
    if (!m.in_tail) {
        out.offset = m.offset;
        out.sliceSize = slice * l.desc.samples;
        out.size = out.sliceSize * depth;
        out.alignment = (UINT)l.alignment;
    } else {
        out.inTail = 1;
        out.alignment = 256;
        if (l.thick) {  // a 3D tail mip is placed by position, not by offset
            out.sliceSize = l.alignment / l.block[2];
            out.tailPosition = m.tail_x | (m.tail_y << 11);
        } else {
            out.offset = m.tail_offset;
            out.sliceSize = slice;
        }
        out.size = out.sliceSize * depth;
    }
    return out;
}

long WINAPI Comp_GetResourceLayout(void* self, XgLayout* out) {
    if (!out) return kInvalidArg;
    memset(out, 0, sizeof(*out));
    const D3D12_RESOURCE_DESC& d = comp(self)->desc;
    const State& s = st(self);
    out->size = s.tex.size;
    out->alignment = s.tex.alignment;
    out->mips = s.mips;
    out->planes = (UINT)s.tex.planes.size();
    out->dimension = (UINT)d.Dimension;
    // The library calls a depth plane "depth" only beside stencil or without mips.
    const bool depth = (d.Flags & lh::xtex::ALLOW_DEPTH_STENCIL) && (s.tex.planes.size() > 1 || s.mips == 1);
    for (size_t pi = 0; pi < s.tex.planes.size() && pi < 4; pi++) {
        const lh::xtex::Plane& p = s.tex.planes[pi];
        const Layout& l = p.layout;
        XgPlane& o = out->plane[pi];
        o.usage = p.stencil ? 8 : depth ? 7 : 1;
        o.size = l.size;
        o.sliceSize = l.slice_size;
        o.offset = p.offset;
        o.alignment = l.alignment;
        o.elementBytes = l.desc.element_bytes;
        o.standardMips = l.first_tail_mip;
        o.tailMips = s.mips - l.first_tail_mip;
        for (size_t i = 0; i < l.mips.size() && i < 15; i++) o.mips[i] = mip_out(d, l, i);
    }
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 10)
        lh::log("XG GetResourceLayout(%s %llux%ux%u, format %d, %u mips, %s) -> %llu bytes, align 0x%llx, %u standard + %u tail mips",
                dim_name((UINT)d.Dimension), d.Width, d.Height, (unsigned)d.DepthOrArraySize, (int)d.Format, s.mips,
                lh::xtex::sw_name(s.tex.planes[0].layout.desc.swizzle), s.tex.size, s.tex.alignment,
                s.tex.planes[0].layout.first_tail_mip, s.mips - s.tex.planes[0].layout.first_tail_mip);
    return kOk;
}

UINT64 WINAPI Comp_SizeBytes(void* self) { return st(self).tex.size; }
UINT64 WINAPI Comp_AlignmentBytes(void* self) { return st(self).tex.alignment; }

// Slot 5 - GetMipLevelOffsetBytes(plane, mip): the mip's first element from the texture's start.
UINT64 WINAPI Comp_MipOffset(void* self, UINT plane, UINT mip) {
    const State& s = st(self);
    if (plane >= s.tex.planes.size()) return 0;
    const lh::xtex::Plane& p = s.tex.planes[plane];
    uint64_t at = 0;
    if (p.layout.offset(mip, 0, 0, 0, at) != lh::xtex::Ok) return 0;
    return p.offset + at;
}

// Slot 6 - GetTexelElementOffsetBytes(plane, mip, x, y, z or slice, sample, bit position*): an
// element's byte offset from the texture's start (the game reads texels of a 128x4 4KB_S
// texture on the CPU through it). 0 if outside: an error as an offset makes it read wild memory.
UINT64 WINAPI Comp_ElementOffset(void* self, UINT plane, UINT mip, UINT64 x, UINT y, UINT z, UINT, UINT* bit) {
    if (bit) *bit = 0;
    const State& s = st(self);
    if (plane >= s.tex.planes.size()) return 0;
    const lh::xtex::Plane& p = s.tex.planes[plane];
    uint64_t at = 0;
    if (p.layout.offset(mip, x > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)x, y, z, at) != lh::xtex::Ok) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 10) lh::log("XG element offset: (%u, %llu, %u, %u) is outside the texture or not addressed", mip, x, y, z);
        return 0;
    }
    return p.offset + at;
}

// Slots 8 and 9 - CopyIntoSubresource(void* textureMemory, UINT plane, UINT subresource, const void*
// src, UINT srcRowPitch, UINT srcDepthPitch) and CopyFromSubresource(void* dst, UINT plane, UINT
// subresource, UINT sample, const void* textureMemory, UINT dstRowPitch, UINT dstDepthPitch).
// Subresource = mip + slice * mips.
long copy(void* self, bool into, uint8_t* tiled, UINT plane, UINT sub, uint8_t* linear, UINT row, UINT depth) {
    const State& s = st(self);
    if (!tiled || !linear || plane >= s.tex.planes.size() || !s.mips) return kInvalidArg;
    const lh::xtex::Plane& p = s.tex.planes[plane];
    const Layout& l = p.layout;
    const UINT mip = sub % s.mips, slice = sub / s.mips;
    if (mip >= l.mips.size()) return kInvalidArg;
    const Mip& m = l.mips[mip];
    const size_t bytes = (size_t)m.width * l.desc.element_bytes;
    const size_t depths = l.desc.dimension == lh::xtex::Tex3d ? m.depth : 1;
    const size_t linearLen = (depths - 1) * depth + (size_t)(m.height - 1) * row + bytes;
    const size_t tiledLen = (size_t)l.size;
    uint8_t* planeMem = tiled + p.offset;
    const lh::xtex::Result r = into ? l.tile(planeMem, tiledLen, mip, slice, linear, linearLen, row, depth)
                                    : l.detile(planeMem, tiledLen, mip, slice, linear, linearLen, row, depth);
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 10 || r != lh::xtex::Ok)
        lh::log("XG %s(sub %u = mip %u slice %u, plane %u): %ux%ux%u elements of %u bytes, %s, row pitch %u -> %s",
                into ? "CopyIntoSubresource" : "CopyFromSubresource", sub, mip, slice, plane, m.width, m.height, m.depth,
                l.desc.element_bytes, lh::xtex::sw_name(l.desc.swizzle), row,
                r == lh::xtex::Ok ? "ok" : r == lh::xtex::Unsupported ? "not addressed (E_NOTIMPL)" : "refused (E_INVALIDARG)");
    return r == lh::xtex::Ok ? kOk : r == lh::xtex::Unsupported ? kNotImpl : kInvalidArg;
}
long WINAPI Comp_CopyIntoSubresource(void* self, void* dst, UINT plane, UINT sub, const void* src, UINT srcRowPitch,
                                     UINT srcDepthPitch) {
    return copy(self, true, (uint8_t*)dst, plane, sub, (uint8_t*)src, srcRowPitch, srcDepthPitch);
}
long WINAPI Comp_CopyFromSubresource(void* self, void* dst, UINT plane, UINT sub, UINT /*sample*/, const void* src,
                                     UINT dstRowPitch, UINT dstDepthPitch) {
    return copy(self, false, (uint8_t*)src, plane, sub, (uint8_t*)dst, dstRowPitch, dstDepthPitch);
}

// Slot 10 - GetResourceTiling(UINT* totalTiles, packed*, shape*, UINT* count (in: room, out:
// written), UINT first, tilings*), in 64 KB tiles of plane 0, for 2D 64 KB modes only (others
// fail, as on the console). The mip tail is the packed part, tile 0 of each slice; tilings list
// the standard mips of every slice in turn; with a tail at most two slices, all but the first
// zeroed (the game reads slice 0 only, game+0x3441f0).
struct PackedMips {
    uint8_t standard, packed;
    UINT tiles, start;
};
struct SubTiling {
    UINT width;
    uint16_t height, depth;
    UINT start;
};
long WINAPI Comp_GetResourceTiling(void* self, UINT* tiles, PackedMips* packed, UINT* shape, UINT* count, UINT first,
                                   SubTiling* tilings) {
    constexpr UINT64 kTile = 64 << 10;
    const State& s = st(self);
    const Layout& l = s.tex.planes[0].layout;
    if (l.alignment != kTile) return kFail;
    if (l.thick) return kNotImpl;
    const UINT standard = l.first_tail_mip;
    const bool tail = standard < s.mips;
    const UINT64 tailTiles = standard == 0 ? l.slice_size / kTile : standard < s.mips ? l.mips[standard - 1].offset / kTile : 0;
    if (tiles) *tiles = (UINT)(l.size / kTile);
    if (packed) *packed = {(uint8_t)standard, (uint8_t)(s.mips - standard), (UINT)tailTiles, 0};
    if (shape) {
        shape[0] = l.block[0] * l.desc.block;
        shape[1] = l.block[1] * l.desc.block;
        shape[2] = l.block[2];
    }
    if (count) {
        const UINT slices = tail ? (l.slices < 2 ? l.slices : 2) : l.slices;
        UINT64 wanted = (UINT64)standard * slices;
        wanted = wanted > first ? wanted - first : 0;
        if (wanted > *count) wanted = *count;
        for (UINT i = 0; i < wanted && tilings; i++) {
            const UINT slice = (first + i) / standard, mip = (first + i) % standard;
            const Mip& m = l.mips[mip];
            if (tail && slice > 0) tilings[i] = {0, 0, 0, 0};
            else
                tilings[i] = {m.pitch / l.block[0], (uint16_t)(m.rows / l.block[1]), 1,
                              (UINT)(((UINT64)slice * l.slice_size + m.offset) / kTile)};
        }
        *count = (UINT)wanted;
    }
    return kOk;
}

// Slot 11 - GetTextureViewDescriptor(plane, UINT out[8]): refused, the descriptor zeroed. Views
// are made through the device, whose heaps hold records of their own.
long WINAPI Comp_ViewDescriptor(void* self, UINT plane, UINT* out) {
    if (out) memset(out, 0, 32);
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 3)
        lh::log("XG: a texture view descriptor was asked for (plane %u, %llux%u format %d); refused", plane,
                comp(self)->desc.Width, comp(self)->desc.Height, (int)comp(self)->desc.Format);
    return kInvalidArg;
}
// Slot 12 - IsTiledResource.
bool WINAPI Comp_IsTiled(void* self) { return st(self).tiled; }
// Slot 13 - GetSwizzlePatternInfo(plane, {equation, block[3]}*).
long WINAPI Comp_SwizzlePattern(void* self, UINT plane, UINT* out) {
    const State& s = st(self);
    if (plane >= s.tex.planes.size() || !out) return kInvalidArg;
    const Layout& l = s.tex.planes[plane].layout;
    out[0] = l.desc.swizzle == lh::xtex::SW_LINEAR ? 0xFFFFFFFFu : l.desc.swizzle;
    out[1] = l.block[0];
    out[2] = l.block[1];
    out[3] = l.thick ? l.block[2] : 1;
    return kOk;
}

void** computer_vt() {
    static void** vt = [] {
        void** v = lh::probe_vtable_copy();
        v[0] = (void*)&Comp_AddRef;
        v[1] = (void*)&Comp_Release;
        v[2] = (void*)&Comp_GetResourceLayout;
        v[3] = (void*)&Comp_SizeBytes;
        v[4] = (void*)&Comp_AlignmentBytes;
        v[5] = (void*)&Comp_MipOffset;
        v[6] = (void*)&Comp_ElementOffset;
        v[8] = (void*)&Comp_CopyIntoSubresource;
        v[9] = (void*)&Comp_CopyFromSubresource;
        v[10] = (void*)&Comp_GetResourceTiling;
        v[11] = (void*)&Comp_ViewDescriptor;
        v[12] = (void*)&Comp_IsTiled;
        v[13] = (void*)&Comp_SwizzlePattern;
        return v;
    }();
    return vt;
}
}  // namespace

LH_EXPORT(lh_XGCreateTextureComputer, "XGCreateTextureComputer")
extern "C" long lh_XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, void** out) {
    if (!desc || !out) return kPointer;
    State* s = new State{};
    if (!lh::console_texture(*desc, s->tex, true)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 20)
            lh::log("XGCreateTextureComputer(%s %llux%ux%u, mips %u, format %d, layout 0x%x, flags 0x%x): no console layout -> E_INVALIDARG",
                    dim_name((UINT)desc->Dimension), desc->Width, desc->Height, (unsigned)desc->DepthOrArraySize,
                    (unsigned)desc->MipLevels, (int)desc->Format, (unsigned)desc->Layout, (unsigned)desc->Flags);
        delete s;
        return kInvalidArg;
    }
    s->mips = (UINT)s->tex.planes[0].layout.mips.size();
    s->tiled = (uint32_t)desc->Layout == lh::xtex::LAYOUT_64KB_UNDEFINED;
    void* obj = lh::make_probe_object("XGTextureAddressComputer", computer_vt(), sizeof(Computer));
    if (!obj) {
        delete s;
        return 0x8007000E;
    }
    comp(obj)->desc = *desc;
    comp(obj)->refs = 1;
    comp(obj)->st = s;
    *out = obj;
    return 0;
}
