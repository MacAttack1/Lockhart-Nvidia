// xtexture_d3d.h - the console texture layout (xtexture.h) of an Xbox D3D12 resource
// description. Shared by xg_xs (XGTextureAddressComputer) and d3d12_xs (#25
// GetResourceAllocationInfo), which must agree on every texture's size and placement: the game
// sizes its texture memory, streams texture data into it from the packs and reads it back, all
// in the console's layout (the packs' compression blocks are cut at console texture sizes).
#pragma once
#include "xtexture.h"
#include <windows.h>
#include <d3d12.h>
#include <cstdlib>

namespace lh {

// The XOR swizzle modes depend on the GPU's pipes. Series X unless LH_CONSOLE=S.
inline xtex::PipeConfig console_pipes() {
    static const xtex::PipeConfig p = [] {
        char v[8] = {};
        const bool s = GetEnvironmentVariableA("LH_CONSOLE", v, sizeof(v)) && (v[0] == 'S' || v[0] == 's');
        return s ? xtex::Pipes8Packers4 : xtex::Pipes32Packers8;
    }();
    return p;
}

inline bool console_dimension(UINT d, xtex::Dimension& out) {
    switch (d) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D: out = xtex::Tex1d; return true;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D: out = xtex::Tex2d; return true;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D: out = xtex::Tex3d; return true;
        default: return false;
    }
}

// The swizzle modes GFX10 refuses for a description (XG's rule): a 2D depth/stencil surface only
// takes the Z-order mode, which takes neither elements wider than 64 bits nor block compression;
// there is no 4 KiB render mode.
inline bool console_mode_allowed(const D3D12_RESOURCE_DESC& d, xtex::Dimension dim, uint32_t sw) {
    const bool depth = (d.Flags & xtex::ALLOW_DEPTH_STENCIL) && dim == xtex::Tex2d;
    xtex::Format f;
    const bool wide = xtex::format((uint32_t)d.Format, f) && (f.bytes > 8 || f.block != 1);
    const bool z = sw == xtex::SW_64KB_Z_X;
    return sw != xtex::SW_4KB_R_X && (!depth || z) && !(z && wide);
}

// The console layout of a texture description (VIctory's resource::texture_layout; with `xg`,
// also XG's own checks: allowed mode, at most 15 mips). XOR modes are configured for the console.
inline bool console_texture(const D3D12_RESOURCE_DESC& d, xtex::Texture& t, bool xg = false) {
    xtex::Dimension dim;
    if (!console_dimension((UINT)d.Dimension, dim) || d.Width > 0xFFFFFFFFull) return false;
    const int sw = xtex::layout_swizzle(dim, (uint32_t)d.Layout, (uint32_t)d.Flags);
    if (sw < 0) return false;
    if (xg && !console_mode_allowed(d, dim, (uint32_t)sw)) return false;
    xtex::TextureDesc td{dim, (uint32_t)d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, (uint32_t)d.Format,
                         d.SampleDesc.Count ? d.SampleDesc.Count : 1, (uint32_t)sw};
    if (xtex::Texture::make(td, t) != xtex::Ok) return false;
    for (auto& p : t.planes) p.layout.configure_xor(console_pipes());
    return !xg || t.planes[0].layout.mips.size() <= 15;
}

}  // namespace lh
