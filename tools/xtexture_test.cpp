// Prints the same table as VIctory's layout dump (tools/xtexture_dump.rs) so the C++ port of the
// console texture layouts can be diffed against the Rust original:
//   clang++ -std=c++17 -O2 -Icommon tools/xtexture_test.cpp -o /tmp/xt && /tmp/xt > cpp.txt
#include "xtexture.h"
#include <cstdio>
#include <string>
using namespace lh::xtex;

static const char* dname(Dimension d) { return d == Tex1d ? "Tex1d" : d == Tex2d ? "Tex2d" : "Tex3d"; }
static const char* ename(Result r) { return r == Invalid ? "Invalid" : r == Unsupported ? "Unsupported" : "TooSmall"; }

int main() {
    const uint32_t formats[] = {2, 10, 24, 28, 41, 45, 49, 56, 61, 71, 74, 77, 80, 83, 95, 98, 20, 55};
    const uint32_t swz[] = {0, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 23, 24, 25, 26, 27};
    const uint32_t sizes[][2] = {{1, 1}, {7, 3}, {64, 64}, {100, 37}, {256, 128}, {513, 1025}, {1024, 2112}, {4096, 4096}, {17, 260}};
    const struct { Dimension d; uint32_t depth; } dims[] = {{Tex2d, 1}, {Tex2d, 6}, {Tex3d, 5}, {Tex1d, 1}};
    const uint32_t mipsList[] = {1, 0, 3};
    char buf[512];
    for (auto& dd : dims)
        for (auto& sz : sizes) {
            const uint32_t w = sz[0], h = dd.d == Tex1d ? 1 : sz[1];
            for (uint32_t f : formats)
                for (uint32_t s : swz)
                    for (uint32_t mips : mipsList)
                        for (int cfg = 0; cfg < 2; cfg++) {
                            TextureDesc td{dd.d, w, h, dd.depth, mips, f, 1, s};
                            Texture t;
                            Result r = Texture::make(td, t);
                            if (r != Ok) {
                                if (cfg == 0) printf("%s %u %u %u %u %u %u ERR %s\n", dname(dd.d), w, h, dd.depth, mips, f, s, ename(r));
                                continue;
                            }
                            std::string line;
                            snprintf(buf, sizeof buf, "%s %u %u %u %u %u %u cfg%d size %llu align %llu", dname(dd.d), w, h, dd.depth, mips, f, s, cfg,
                                     (unsigned long long)t.size, (unsigned long long)t.alignment);
                            line += buf;
                            for (const Plane& p : t.planes) {
                                Layout l = p.layout;
                                l.configure_xor(cfg == 0 ? Pipes8Packers4 : Pipes32Packers8);
                                snprintf(buf, sizeof buf, " | off %llu ss %llu sl %u blk [%u, %u, %u] ftm %u bf1 %llu", (unsigned long long)p.offset,
                                         (unsigned long long)l.slice_size, l.slices, l.block[0], l.block[1], l.block[2], l.first_tail_mip,
                                         (unsigned long long)l.bytes_from(1));
                                line += buf;
                                uint64_t hsh = 1469598103934665603ull;
                                for (size_t i = 0; i < l.mips.size(); i++) {
                                    const Mip& m = l.mips[i];
                                    char tail[64];
                                    if (m.in_tail) snprintf(tail, sizeof tail, "Some((%u, %u, %u))", m.tail_offset, m.tail_x, m.tail_y);
                                    else snprintf(tail, sizeof tail, "None");
                                    snprintf(buf, sizeof buf, " [%u %u %u %u %u %u %llu %s]", m.width, m.height, m.depth, m.pitch, m.rows, m.depth_pitch,
                                             (unsigned long long)m.offset, tail);
                                    line += buf;
                                    const uint32_t zs = dd.d == Tex3d ? m.depth : (l.slices < dd.depth ? l.slices : dd.depth);
                                    auto step = [](uint32_t n) { return n > 64 ? n / 61 + 1 : 1u; };
                                    for (uint32_t z = 0; z < zs; z++)
                                        for (uint32_t y = 0; y < m.height; y += step(m.height))
                                            for (uint32_t x = 0; x < m.width; x += step(m.width)) {
                                                uint64_t v;
                                                if (l.offset((uint32_t)i, x, y, z, v) != Ok) v = ~0ull;
                                                hsh = (hsh ^ v) * 1099511628211ull;
                                            }
                                }
                                snprintf(buf, sizeof buf, " h %llx", (unsigned long long)hsh);
                                line += buf;
                            }
                            puts(line.c_str());
                        }
        }
}
