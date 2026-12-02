// Detile/tile round trips, printed like VIctory's (tools/xtexture_dump.rs, detile part).
#include "xtexture.h"
#include <cstdio>
using namespace lh::xtex;
int main() {
    const uint32_t formats[] = {10, 28, 49, 61, 71, 77, 98, 2};
    const uint32_t swz[] = {0, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 24, 25, 26, 27};
    const struct { Dimension d; uint32_t depth; } dims[] = {{Tex2d, 1}, {Tex2d, 3}, {Tex3d, 5}};
    const uint32_t sizes[][2] = {{7, 3}, {100, 37}, {256, 128}, {300, 70}};
    for (auto& dd : dims) for (auto& sz : sizes) for (uint32_t f : formats) for (uint32_t s : swz) for (uint32_t mips : {1u, 0u}) {
        TextureDesc td{dd.d, sz[0], sz[1], dd.depth, mips, f, 1, s};
        Texture t;
        if (Texture::make(td, t) != Ok) continue;
        Layout l = t.planes[0].layout;
        l.configure_xor(Pipes32Packers8);
        std::vector<uint8_t> tiled(l.size);
        for (size_t i = 0; i < tiled.size(); i++) tiled[i] = (uint8_t)(((uint64_t)i * 2654435761ull) >> 7);
        const size_t n = l.desc.element_bytes;
        uint64_t h = 1469598103934665603ull;
        const uint32_t nsl = dd.d == Tex3d ? 1 : dd.depth;
        for (uint32_t mip = 0; mip < l.mips.size(); mip++) for (uint32_t sl = 0; sl < nsl; sl++) {
            const Mip m = l.mips[mip];
            const size_t rp = m.width * n + 3, dp = rp * m.height;
            std::vector<uint8_t> lin(dp * m.depth);
            Result r = l.detile(tiled.data(), tiled.size(), mip, sl, lin.data(), lin.size(), rp, dp);
            h = (h ^ (uint64_t)(r == Ok)) * 1099511628211ull;
            for (uint8_t b : lin) h = (h ^ b) * 1099511628211ull;
            std::vector<uint8_t> back(l.size);
            Result r2 = l.tile(back.data(), back.size(), mip, sl, lin.data(), lin.size(), rp, dp);
            h = (h ^ (uint64_t)(r2 == Ok)) * 1099511628211ull;
            for (uint8_t b : back) h = (h ^ b) * 1099511628211ull;
        }
        printf("%s %u %u %u %u %u %u %llx\n", dd.d == Tex2d ? "Tex2d" : "Tex3d", sz[0], sz[1], dd.depth, f, s, mips, (unsigned long long)h);
    }
}
