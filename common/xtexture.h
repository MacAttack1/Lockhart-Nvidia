// xtexture.h - texture layouts of the console GPU (RDNA2, GFX10.3): a texture's size and
// alignment, where each mip and array slice starts, the address of each element, and copies
// between tiled memory and linear rows.
//
// A C++ port of VIctory's crates/victory-formats/src/texture.rs (GPL-3.0, like this project),
// whose algorithm follows AMD's address library (addrlib, as shipped in Mesa under
// src/amd/addrlib: gfx10addrlib.cpp, addrlib2.cpp, gfx10SwizzlePattern.h). addrlib carries
// this notice:
//
//   Copyright (C) 2007-2026 Advanced Micro Devices, Inc. All rights reserved.
//   SPDX-License-Identifier: MIT
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this
//   software and associated documentation files (the "Software"), to deal in the Software
//   without restriction, including without limitation the rights to use, copy, modify, merge,
//   publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
//   to whom the Software is furnished to do so, subject to the following conditions: the above
//   copyright notice and this permission notice shall be included in all copies or substantial
//   portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//   EXPRESS OR IMPLIED.
//
// Units: an element is a texel, or a 4x4 block of a block-compressed format. Mips of one array
// slice (or one depth slab of a thick 3D texture) are stored together, smallest first: the mip
// tail (the small mips sharing one block) at offset 0, mip 0 last.
//
// Portable (no Windows headers): tools/xtexture_test.cpp checks it against VIctory's Rust.
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace lh::xtex {

// ---------------------------------------------------------------- swizzle modes (ADDR_SW_*)
enum : uint32_t {
    SW_LINEAR = 0, SW_256B_S = 1, SW_256B_D = 2, SW_4KB_S = 5, SW_4KB_D = 6, SW_64KB_S = 9, SW_64KB_D = 10,
    SW_64KB_S_T = 17, SW_64KB_D_T = 18, SW_4KB_S_X = 21, SW_4KB_D_X = 22, SW_4KB_R_X = 23, SW_64KB_Z_X = 24,
    SW_64KB_S_X = 25, SW_64KB_D_X = 26, SW_64KB_R_X = 27,
};
// log2 of the block size in bytes (0 linear); -1 for a mode GFX10 does not have.
inline int block_log2(uint32_t sw) {
    switch (sw) {
        case 0: return 0;
        case 1: case 2: return 8;
        case 5: case 6: case 21: case 22: case 23: return 12;
        case 9: case 10: case 17: case 18: case 24: case 25: case 26: case 27: return 16;
        default: return -1;
    }
}
inline bool sw_standard(uint32_t sw) { return sw == 1 || sw == 5 || sw == 9 || sw == 17 || sw == 21 || sw == 25; }
inline bool sw_display(uint32_t sw) { return sw == 2 || sw == 6 || sw == 10 || sw == 18 || sw == 22 || sw == 26; }
inline bool sw_z(uint32_t sw) { return sw == 24; }
inline bool sw_xor(uint32_t sw) { return sw >= 16; }  // pipe/bank XOR: depends on the GPU's pipes
inline const char* sw_name(uint32_t sw) {
    switch (sw) {
        case 0: return "LINEAR"; case 1: return "256B_S"; case 2: return "256B_D"; case 5: return "4KB_S";
        case 6: return "4KB_D"; case 9: return "64KB_S"; case 10: return "64KB_D"; case 17: return "64KB_S_T";
        case 18: return "64KB_D_T"; case 21: return "4KB_S_X"; case 22: return "4KB_D_X"; case 23: return "4KB_R_X";
        case 24: return "64KB_Z_X"; case 25: return "64KB_S_X"; case 26: return "64KB_D_X"; case 27: return "64KB_R_X";
        default: return "?";
    }
}

enum Dimension { Tex1d, Tex2d, Tex3d };
enum Result { Ok = 0, Invalid, Unsupported, TooSmall };
// GFX10.3 pipes/packers: Series S 8 pipes 4 packers (0), Series X 32 pipes 8 packers (1).
enum PipeConfig { Pipes8Packers4 = 0, Pipes32Packers8 = 1 };

struct Desc {  // one plane
    Dimension dimension;
    uint32_t width, height;  // texels
    uint32_t depth;          // depth of a 3D texture, else the array size
    uint32_t mips;
    uint32_t element_bytes;  // 1, 2, 4, 8 or 16
    uint32_t block;          // texels per element side: 1, or 4 for block compression
    uint32_t samples;
    uint32_t swizzle;
};

namespace detail {
inline uint32_t div_ceil(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
inline uint32_t next_mul(uint32_t a, uint32_t b) { return div_ceil(a, b) * b; }
inline uint64_t next_mul64(uint64_t a, uint64_t b) { return (a + b - 1) / b * b; }
inline uint32_t tz(uint64_t v) {
    if (!v) return 64;
    uint32_t n = 0;
    while (!(v & 1)) { v >>= 1; n++; }
    return n;
}
inline uint32_t popcount(uint32_t v) {
    uint32_t n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}
inline uint32_t bit_width(uint32_t v) {
    uint32_t n = 0;
    for (; v; v >>= 1) n++;
    return n;
}
inline bool pow2(uint32_t v) { return v && !(v & (v - 1)); }
inline uint32_t max1(uint32_t v) { return v ? v : 1; }
// Elements along one side of a mip as data and copies see it.
inline uint32_t dim(uint32_t texels, uint32_t mip, uint32_t block) { return div_ceil(max1(texels >> mip), block); }
// Elements along one side for placement: addrlib halves mip 0's elements rounding up.
inline uint32_t padded_dim(uint32_t texels, uint32_t mip, uint32_t block) {
    return div_ceil(div_ceil(max1(texels), block), 1u << mip);
}
constexpr uint32_t kMaxMips = 16;
constexpr uint32_t kMaxExtent = 1u << 14;
constexpr uint32_t kBlock256_2d[5][2] = {{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}};
constexpr uint32_t kBlock256_3d[5][3] = {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}};
constexpr uint32_t kBlock1k_3d[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};

// Micro tile (256 bytes) patterns by log2 element size: for each address bit the coordinate bit
// it takes, "--" inside an element. Thin S, thin D, thick S (also the D 3D modes).
inline const char* micro(int kind, uint32_t element_log2) {
    static const char* const k[3][5] = {
        {"x0x1x2x3y0y1y2y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1y2x2", "------x0y0y1x1x2", "--------y0y1x0x1"},
        {"x0x1x2y1y0y2x3y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1x2y2", "------x0y0x1x2y1", "--------x0y0x1y1"},
        {"x0x1z0y0z1y1x2z2", "--x0z0y0z1y1x1z2", "----x0y0z0y1x1z1", "------x0z0y0x1z1", "--------z0y0x0z1"},
    };
    return k[kind][element_log2];
}
struct Pattern {
    std::vector<uint32_t> axis[3];  // byte offset inside a block for each coordinate along x, y, z
};
inline Pattern make_pattern(int kind, uint32_t element_log2, uint32_t block_log2) {
    std::vector<uint32_t> bits[3];
    const char* m = micro(kind, element_log2);
    for (uint32_t bit = 0; bit < 8; bit++) {
        char a = m[2 * bit], idx = m[2 * bit + 1];
        int axis = a == 'x' ? 0 : a == 'y' ? 1 : a == 'z' ? 2 : -1;
        if (axis < 0) continue;
        size_t i = (size_t)(idx - '0');
        if (bits[axis].size() <= i) bits[axis].resize(i + 1, 0);
        bits[axis][i] = bit;
    }
    static const int thin[2] = {1, 0}, thick[3] = {1, 0, 2};
    const int* order = kind == 2 ? thick : thin;
    const int n = kind == 2 ? 3 : 2;
    for (uint32_t bit = 8, k = 0; bit < block_log2; bit++, k++) bits[order[k % n]].push_back(bit);
    Pattern p;
    for (int a = 0; a < 3; a++) {
        const size_t count = (size_t)1 << bits[a].size();
        p.axis[a].resize(count);
        for (size_t c = 0; c < count; c++) {
            uint32_t v = 0;
            for (size_t i = 0; i < bits[a].size(); i++) v += (uint32_t)((c >> i) & 1) << bits[a][i];
            p.axis[a][c] = v;
        }
    }
    return p;
}

#include "xtexture_xor.inc"

// Row of kXorPatterns for an XOR mode (GetSwizzlePatternInfo): thick 3D has its own S/D rows.
inline int xor_family(uint32_t sw, bool thick) {
    if (sw == 24) return 4;
    if (sw == 27) return 7;
    if (!thick) {
        switch (sw) { case 21: return 0; case 22: return 1; case 17: return 2; case 18: return 3;
                      case 25: return 5; case 26: return 6; }
    } else {
        switch (sw) { case 21: return 8; case 17: return 9; case 25: return 10; case 26: return 11; }
    }
    return -1;
}
// ComputeOffsetFromSwizzlePattern: each address bit is the parity of the coordinate bits named.
inline uint64_t xor_offset(const uint16_t (*pattern)[3], uint32_t bits, uint32_t x, uint32_t y, uint32_t z) {
    uint64_t r = 0;
    for (uint32_t i = 0; i < bits; i++) {
        uint32_t parity = (x & pattern[i][0]) ^ (y & pattern[i][1]) ^ (z & pattern[i][2]);
        r |= (uint64_t)(popcount(parity) & 1) << i;
    }
    return r;
}
}  // namespace detail

struct Mip {
    uint32_t width, height, depth;  // elements (depth 1 unless 3D)
    uint32_t pitch, rows, depth_pitch;  // padded elements
    uint64_t offset;  // byte offset of its first block in the slice (0 in the tail)
    bool in_tail;
    uint32_t tail_offset, tail_x, tail_y;  // in the mip tail: offset in the tail block, start element
};

struct Layout {
    Desc desc{};
    uint32_t block[3]{};  // block dimensions in elements (linear: pitch alignment, 1, 1)
    bool thick = false;
    uint32_t slices = 0;
    uint64_t slice_size = 0, size = 0, alignment = 0;
    uint32_t first_tail_mip = 0;
    std::vector<Mip> mips;
    detail::Pattern pattern;  // empty for linear and unaddressable modes
    const uint16_t (*xorp)[3] = nullptr;  // set by configure_xor

    static Result make(const Desc& d, Layout& out) {
        using namespace detail;
        const int bl = block_log2(d.swizzle);
        if (bl < 0) return Invalid;
        const bool valid = d.width >= 1 && d.width <= kMaxExtent && d.height >= 1 && d.height <= kMaxExtent &&
                           d.depth >= 1 && d.depth <= kMaxExtent && d.mips >= 1 && d.mips <= kMaxMips &&
                           pow2(d.element_bytes) && d.element_bytes <= 16 && (d.block == 1 || d.block == 4) &&
                           pow2(d.samples) && d.samples <= 8 &&
                           (d.samples == 1 || (d.block == 1 && d.dimension == Tex2d && d.mips == 1 && d.swizzle != SW_LINEAR)) &&
                           (d.dimension != Tex1d || (d.height == 1 && d.block == 1)) &&
                           (d.dimension != Tex3d || d.swizzle == 0 || d.swizzle == 5 || d.swizzle == 9 ||
                            d.swizzle == 17 || d.swizzle == 21 || (d.swizzle >= 24 && d.swizzle <= 27));
        if (!valid) return Invalid;
        out = Layout{};
        if (bl == 0) out.make_linear(d);
        else out.make_tiled(d, (uint32_t)bl);
        return Ok;
    }

    // HwlComputeSurfaceInfoLinear: rows aligned to 256 bytes, mips packed smallest first.
    void make_linear(const Desc& d) {
        using namespace detail;
        desc = d;
        const uint64_t bpe = d.element_bytes;
        const uint32_t align = 256 / d.element_bytes;
        const bool three_d = d.dimension == Tex3d;
        mips.resize(d.mips);
        uint64_t offset = 0;
        for (int i = (int)d.mips - 1; i >= 0; i--) {
            const uint32_t h = padded_dim(d.height, i, d.block);
            const uint32_t pitch = next_mul(padded_dim(d.width, i, d.block), align);
            Mip& m = mips[i];
            m = Mip{dim(d.width, i, d.block), dim(d.height, i, d.block), three_d ? dim(d.depth, i, 1) : 1u,
                    pitch, h, three_d ? d.depth : 1u, offset, false, 0, 0, 0};
            offset += (uint64_t)pitch * h * bpe;
        }
        block[0] = align; block[1] = 1; block[2] = 1;
        thick = false;
        slices = d.depth;
        slice_size = offset;
        size = offset * d.depth;
        alignment = 256;
        first_tail_mip = d.mips;
    }

    void make_tiled(const Desc& d, uint32_t bl) {
        using namespace detail;
        desc = d;
        const uint32_t el = tz(d.element_bytes);
        const uint64_t bpe = d.element_bytes;
        const uint64_t block_bytes = 1ull << bl;
        thick = d.dimension == Tex3d && (sw_standard(d.swizzle) || sw_display(d.swizzle));
        if (thick) {  // ComputeThickBlockDimension
            const uint32_t amp = (bl - 10) / 3, rest = (bl - 10) % 3;
            const uint32_t* b = kBlock1k_3d[el];
            block[0] = b[0] << amp;
            block[1] = b[1] << (amp + rest / 2);
            block[2] = b[2] << (amp + (rest != 0 ? 1 : 0));
        } else {  // ComputeThinBlockDimension
            const uint32_t samples_log2 = tz(d.samples);
            const uint32_t elements_log2 = bl - el - samples_log2;
            const bool wide = (samples_log2 & 1) == 0 || (bl & 1) != 0;
            const uint32_t w = (elements_log2 + (wide ? 1 : 0)) / 2;
            block[0] = 1u << w; block[1] = 1u << (elements_log2 - w); block[2] = 1;
        }
        uint32_t nslices = next_mul(d.depth, block[2]);
        const bool three_d = d.dimension == Tex3d;
        auto mip_depth = [&](uint32_t i) { return thick ? padded_dim(d.depth, i, 1) : 1u; };
        auto depth_of = [&](uint32_t i) { return three_d ? dim(d.depth, i, 1) : 1u; };
        auto width = [&](uint32_t i) { return dim(d.width, i, d.block); };
        auto height = [&](uint32_t i) { return dim(d.height, i, d.block); };
        first_tail_mip = d.mips;
        uint64_t ssize = 0;
        mips.clear();
        if (d.mips == 1) {
            Mip m{width(0), height(0), depth_of(0), next_mul(width(0), block[0]), next_mul(height(0), block[1]),
                  three_d ? nslices : 1u, 0, false, 0, 0, 0};
            mips.push_back(m);
            ssize = (uint64_t)m.pitch * m.rows * bpe * d.samples;
        } else {
            uint32_t tail_max[3] = {block[0], block[1], block[2]};  // GetMipTailDim
            if (thick) {
                switch (bl % 3) { case 0: tail_max[1] >>= 1; break; case 1: tail_max[0] >>= 1; break; default: tail_max[2] >>= 1; }
            } else {
                tail_max[0] >>= 1;
            }
            const uint32_t effective = thick ? bl - (bl - 8) / 3 : bl;  // GetMaxNumMipsInTail
            const uint32_t max_in_tail = effective == 8 ? 0 : (effective <= 11 ? 1 + (1u << (effective - 9)) : effective - 4);
            uint32_t fixed[2] = {tail_max[0], tail_max[1]};  // dsMipmapHtileFix
            if (sw_z(d.swizzle) && el <= 1) {
                fixed[0] /= kBlock256_2d[el][0] / kBlock256_2d[2][0];
                fixed[1] /= kBlock256_2d[el][1] / kBlock256_2d[2][1];
            }
            uint64_t sizes[kMaxMips] = {};
            for (uint32_t i = 0; i < d.mips; i++) {
                const uint32_t w = padded_dim(d.width, i, d.block), h = padded_dim(d.height, i, d.block);
                if (w <= fixed[0] && h <= fixed[1] && d.mips - i <= max_in_tail) {
                    first_tail_mip = i;
                    ssize += block_bytes / block[2];
                    break;
                }
                const uint32_t pitch = next_mul(w, block[0]), rows = next_mul(h, block[1]);
                const uint32_t depth = next_mul(mip_depth(i), block[2]);
                const uint64_t one = (uint64_t)pitch * rows * bpe;
                ssize += one;
                sizes[i] = one * block[2];
                mips.push_back(Mip{width(i), height(i), depth_of(i), pitch, rows, three_d ? depth : 1u, 0, false, 0, 0, 0});
            }
            uint64_t offset = first_tail_mip < d.mips ? block_bytes : 0;  // standard mips from the smallest up
            for (int i = (int)first_tail_mip - 1; i >= 0; i--) {
                mips[i].offset = offset;
                offset += sizes[i];
            }
            uint32_t mic[2];
            if (thick) { mic[0] = kBlock256_3d[el][0]; mic[1] = kBlock256_3d[el][1]; }
            else { mic[0] = kBlock256_2d[el][0]; mic[1] = kBlock256_2d[el][1]; }
            uint32_t pitch = tail_max[0], rows = tail_max[1];
            for (uint32_t i = first_tail_mip; i < d.mips; i++) {
                const uint32_t m = max_in_tail - 1 - (i - first_tail_mip);
                const uint32_t toff = m > 6 ? (16u << m) : (m << 8);
                auto bits = [&](uint32_t from) {
                    uint32_t v = 0;
                    for (uint32_t b = 0; b < 6; b++) v += ((toff >> (from + 2 * b)) & 1) << b;
                    return v;
                };
                uint32_t x = bits(9), y = bits(8);
                if (bl & 1) {
                    uint32_t t = x; x = y; y = t;
                    if (el & 1) { y = (y << 1) | (x & 1); x >>= 1; }
                }
                mips.push_back(Mip{width(i), height(i), depth_of(i), pitch, rows,
                                   thick ? next_mul(mip_depth(i), kBlock256_3d[el][2]) : 1u, 0, true, toff,
                                   x * mic[0], y * mic[1]});
                pitch = (pitch >> 1) > mic[0] ? pitch >> 1 : mic[0];
                rows = (rows >> 1) > mic[1] ? rows >> 1 : mic[1];
            }
        }
        const uint64_t slab = thick ? block[2] : 1;
        slice_size = ssize * slab;
        slices = nslices / block[2];
        size = slice_size * slices;
        alignment = block_bytes;
        if (!sw_xor(d.swizzle) && d.samples == 1) pattern = make_pattern(thick ? 2 : (sw_display(d.swizzle) ? 1 : 0), el, bl);
    }

    // Addressing for an XOR mode with the console's pipes (texture memory on a block boundary).
    void configure_xor(PipeConfig config) {
        if (!sw_xor(desc.swizzle) || desc.samples != 1) return;
        const int family = detail::xor_family(desc.swizzle, thick);
        if (family < 0) return;
        xorp = detail::kXorPatterns[(int)config][family][detail::tz(desc.element_bytes)];
    }
    bool addressable() const { return desc.swizzle == SW_LINEAR || !pattern.axis[0].empty() || xorp; }

    void split(uint32_t z, uint32_t& slice, uint32_t& inner) const {
        if (thick) { slice = z / block[2]; inner = z % block[2]; }
        else { slice = z; inner = 0; }
    }
    uint64_t row(const Mip& m, uint32_t y, uint32_t z) const {
        const uint32_t bw = block[0], bh = block[1], log2 = detail::tz(alignment);
        y += m.in_tail ? m.tail_y : 0;
        const uint64_t blocks = (uint64_t)(y / bh) * (m.pitch / bw);
        return (blocks << log2) + (uint64_t)(pattern.axis[1][y % bh] | pattern.axis[2][z]);
    }
    uint64_t column(const Mip& m, uint32_t x) const {
        const uint32_t bw = block[0];
        x += m.in_tail ? m.tail_x : 0;
        return ((uint64_t)(x / bw) << detail::tz(alignment)) + pattern.axis[0][x % bw];
    }
    uint64_t xor_address(const Mip& m, uint32_t x, uint32_t y, uint32_t z) const {
        const uint32_t bw = block[0], bh = block[1], log2 = detail::tz(alignment);
        if (m.in_tail) { x += m.tail_x; y += m.tail_y; }
        uint32_t slice, inner;
        split(z, slice, inner);
        const uint64_t blocks = (uint64_t)(y / bh) * (m.pitch / bw) + x / bw;
        return (uint64_t)slice * slice_size + m.offset + (blocks << log2) + detail::xor_offset(xorp, log2, x, y, z);
    }
    // Byte offset of element (x, y) of mip `mip` in array slice or depth slice z.
    Result offset(uint32_t mip, uint32_t x, uint32_t y, uint32_t z, uint64_t& out) const {
        if (mip >= mips.size()) return Invalid;
        const Mip& m = mips[mip];
        const uint32_t depth = desc.dimension == Tex3d ? m.depth : slices;
        const bool inside = x < m.width && y < m.height && z < depth;
        if (!inside) return Invalid;
        if (!addressable()) return Unsupported;
        if (xorp) { out = xor_address(m, x, y, z); return Ok; }
        uint32_t slice, inner;
        split(z, slice, inner);
        const uint64_t base = (uint64_t)slice * slice_size + m.offset;
        if (desc.swizzle == SW_LINEAR) {
            out = base + ((uint64_t)y * m.pitch + x) * desc.element_bytes;
            return Ok;
        }
        out = base + row(m, y, inner) + column(m, x);
        return Ok;
    }

    // Bytes from the texture's start that mip `first` and the smaller ones take (streamed
    // textures have memory for the smaller mips only).
    uint64_t bytes_from(uint32_t first) const {
        const bool whole = first == 0 || slices != 1 || thick || desc.dimension == Tex3d || desc.samples != 1 ||
                           first >= desc.mips;
        if (whole) return size;
        uint64_t best = 0;
        bool any = false;
        for (size_t i = first; i < mips.size(); i++) {
            const Mip& m = mips[i];
            const uint64_t end = m.in_tail ? alignment : m.offset + (uint64_t)m.pitch * m.rows * desc.element_bytes;
            if (!any || end > best) best = end;
            any = true;
        }
        if (!any) return size;
        return best < size ? best : size;
    }

    // Copy one subresource between tiled memory and linear rows (DETILE: tiled -> linear).
    // mip `mip` of array slice `slice` (3D: every depth slice of the mip, slice 0).
    Result detile(const uint8_t* tiled, size_t tiled_len, uint32_t mip, uint32_t slice, uint8_t* linear,
                  size_t linear_len, size_t row_pitch, size_t depth_pitch) const {
        return walk(true, const_cast<uint8_t*>(tiled), tiled_len, mip, slice, linear, linear_len, row_pitch, depth_pitch);
    }
    Result tile(uint8_t* tiled, size_t tiled_len, uint32_t mip, uint32_t slice, const uint8_t* linear, size_t linear_len,
                size_t row_pitch, size_t depth_pitch) const {
        return walk(false, tiled, tiled_len, mip, slice, const_cast<uint8_t*>(linear), linear_len, row_pitch, depth_pitch);
    }

private:
    Result walk(bool det, uint8_t* tiled, size_t tiled_len, uint32_t mip, uint32_t slice, uint8_t* linear,
                size_t linear_len, size_t row_pitch, size_t depth_pitch) const {
        if (mip >= mips.size()) return Invalid;
        const Mip& m = mips[mip];
        const uint32_t depth = m.depth;
        uint32_t first;
        if (desc.dimension == Tex3d) {
            if (slice != 0) return Invalid;
            first = 0;
        } else {
            first = slice;
        }
        if (first >= slices) return Invalid;
        if (!addressable()) return Unsupported;
        const size_t n = desc.element_bytes;
        const size_t bytes = (size_t)m.width * n;
        const size_t slice_bytes = (size_t)(m.height - 1) * row_pitch + bytes;
        if (depth > 1 && depth_pitch < slice_bytes) return TooSmall;
        const size_t need = (size_t)(depth - 1) * depth_pitch + slice_bytes;
        const uint64_t tiled_need = det ? bytes_from(mip) : size;
        if (tiled_len < tiled_need || linear_len < need || row_pitch < bytes) return TooSmall;
        auto copy = [&](size_t t, size_t l, size_t len) {
            if (det) memcpy(linear + l, tiled + t, len);
            else memcpy(tiled + t, linear + l, len);
        };
        if (xorp) {
            for (uint32_t z = 0; z < depth; z++)
                for (uint32_t y = 0; y < m.height; y++)
                    for (uint32_t x = 0; x < m.width; x++)
                        copy((size_t)xor_address(m, x, y, first + z), z * depth_pitch + y * row_pitch + x * n, n);
            return Ok;
        }
        const bool lin = desc.swizzle == SW_LINEAR;
        // The row and depth give one base for every column: the same runs repeat on every row.
        struct Run { size_t tiled, linear, len; };
        std::vector<Run> runs;
        if (!lin) {
            size_t first_linear = 0, first_tiled = (size_t)column(m, 0);
            for (uint32_t x = 1; x < m.width; x++) {
                const size_t off = (size_t)column(m, x), at = x * n;
                if (off != first_tiled + (at - first_linear)) {
                    runs.push_back({first_tiled, first_linear, at - first_linear});
                    first_tiled = off;
                    first_linear = at;
                }
            }
            runs.push_back({first_tiled, first_linear, bytes - first_linear});
        }
        for (uint32_t z = 0; z < depth; z++) {
            uint32_t s, inner;
            split(first + z, s, inner);
            const uint64_t base = (uint64_t)s * slice_size + m.offset;
            for (uint32_t y = 0; y < m.height; y++) {
                const size_t linear_row = z * depth_pitch + y * row_pitch;
                if (lin) {
                    copy((size_t)(base + (uint64_t)y * m.pitch * n), linear_row, bytes);
                } else {
                    const size_t tiled_row = (size_t)(base + row(m, y, inner));
                    for (const Run& r : runs) copy(tiled_row + r.tiled, linear_row + r.linear, r.len);
                }
            }
        }
        return Ok;
    }
};

// What a DXGI format stores per element: bytes, texels per side, stencil as a second plane.
struct Format {
    uint32_t bytes, block;
    bool stencil;
};
inline bool format(uint32_t dxgi, Format& f) {
    if (dxgi >= 1 && dxgi <= 4) f = {16, 1, false};
    else if (dxgi >= 9 && dxgi <= 18) f = {8, 1, false};
    else if ((dxgi >= 19 && dxgi <= 22) || (dxgi >= 44 && dxgi <= 47)) f = {4, 1, true};
    else if ((dxgi >= 23 && dxgi <= 43) || dxgi == 67 || (dxgi >= 87 && dxgi <= 93) || dxgi == 116 || dxgi == 117 ||
             dxgi == 189 || dxgi == 191) f = {4, 1, false};
    else if ((dxgi >= 48 && dxgi <= 59) || dxgi == 85 || dxgi == 86 || dxgi == 115) f = {2, 1, false};
    else if (dxgi >= 118 && dxgi <= 120) f = {2, 1, true};
    else if ((dxgi >= 60 && dxgi <= 65) || dxgi == 190) f = {1, 1, false};
    else if ((dxgi >= 70 && dxgi <= 72) || (dxgi >= 79 && dxgi <= 81)) f = {8, 4, false};
    else if ((dxgi >= 73 && dxgi <= 78) || (dxgi >= 82 && dxgi <= 84) || (dxgi >= 94 && dxgi <= 99)) f = {16, 4, false};
    else return false;
    return true;
}

constexpr uint32_t ALLOW_RENDER_TARGET = 1, ALLOW_DEPTH_STENCIL = 2;
constexpr uint32_t LAYOUT_64KB_UNDEFINED = 2, LAYOUT_64KB_STANDARD = 3;

// Swizzle mode of a D3D12-style description's layout field and flags; -1 if none.
//  0: the library's pick (linear 1D, XOR modes for depth / render targets, else 4 KiB standard);
//  1: linear; 2, 3: 64 KiB standard (not 1D, not depth); 0x100 | mode: that mode.
inline int layout_swizzle(Dimension dimension, uint32_t layout, uint32_t flags) {
    if (layout == 0) {
        if (dimension == Tex1d) return SW_LINEAR;
        if (flags & ALLOW_DEPTH_STENCIL) return SW_64KB_Z_X;
        if (flags & ALLOW_RENDER_TARGET) return SW_64KB_R_X;
        return SW_4KB_S;
    }
    if (layout == 1) return SW_LINEAR;
    if ((layout == LAYOUT_64KB_UNDEFINED || layout == LAYOUT_64KB_STANDARD) && dimension != Tex1d &&
        !(flags & ALLOW_DEPTH_STENCIL))
        return SW_64KB_S;
    if ((layout & ~0xffu) == 0x100) return (int)(layout & 0xff);
    return -1;
}

struct TextureDesc {
    Dimension dimension;
    uint32_t width, height, depth_or_array, mips /*0: full chain*/, format, samples, swizzle;
};
struct Plane {
    uint64_t offset;
    bool stencil;
    Layout layout;
};
// Every data plane (depth, then stencil). No compression metadata planes (HTILE/CMASK/DCC).
struct Texture {
    std::vector<Plane> planes;
    uint64_t size = 0, alignment = 0;

    static Result make(const TextureDesc& t, Texture& out) {
        Format f;
        if (!format(t.format, f)) return Invalid;
        const uint32_t depth3d = t.dimension == Tex3d ? t.depth_or_array : 1;
        uint32_t mips = t.mips;
        if (!mips) {
            uint32_t big = t.width > t.height ? t.width : t.height;
            if (depth3d > big) big = depth3d;
            mips = detail::bit_width(detail::max1(big));
        }
        auto plane = [&](uint32_t bytes) {
            return Desc{t.dimension, t.width, t.height, t.depth_or_array, mips, bytes, f.block, detail::max1(t.samples), t.swizzle};
        };
        out = Texture{};
        Plane p0{0, false, {}};
        Result r = Layout::make(plane(f.bytes), p0.layout);
        if (r != Ok) return r;
        out.planes.push_back(std::move(p0));
        if (f.stencil) {
            Plane p1{0, true, {}};
            r = Layout::make(plane(1), p1.layout);
            if (r != Ok) return r;
            p1.offset = detail::next_mul64(out.planes[0].layout.size, p1.layout.alignment);
            out.planes.push_back(std::move(p1));
        }
        const Plane& last = out.planes.back();
        out.size = last.offset + last.layout.size;
        out.alignment = 1;
        for (const Plane& p : out.planes)
            if (p.layout.alignment > out.alignment) out.alignment = p.layout.alignment;
        return Ok;
    }
};

}  // namespace lh::xtex
