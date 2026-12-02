// Reference output for tools/xtexture_*test.cpp: build as an example of a crate holding VIctory's
// crates/victory-formats/src/texture.rs as `vtex::texture`, run, and diff with the C++ output.
use vtex::texture::*;
fn main() {
    let formats = [2u32, 10, 24, 28, 41, 45, 49, 56, 61, 71, 74, 77, 80, 83, 95, 98, 20, 55];
    let swz = [0u32, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 23, 24, 25, 26, 27];
    let sizes = [(1u32, 1u32), (7, 3), (64, 64), (100, 37), (256, 128), (513, 1025), (1024, 2112), (4096, 4096), (17, 260)];
    let dims = [(Dimension::Tex2d, 1u32), (Dimension::Tex2d, 6), (Dimension::Tex3d, 5), (Dimension::Tex1d, 1)];
    for &(dimn, depth) in &dims {
        for &(w, h0) in &sizes {
            let h = if dimn == Dimension::Tex1d { 1 } else { h0 };
            for &f in &formats {
                for &s in &swz {
                    for &mips in &[1u32, 0, 3] {
                        for &cfg in &[0u32, 1] {
                        let d = TextureDesc { dimension: dimn, width: w, height: h, depth_or_array: depth, mips, format: f, samples: 1, swizzle: Swizzle(s) };
                        let t = match Texture::new(&d) { Ok(t) => t, Err(e) => { if cfg==0 { println!("{:?} {} {} {} {} {} {} ERR {:?}", dimn, w, h, depth, mips, f, s, e); } continue; } };
                        let mut line = format!("{:?} {} {} {} {} {} {} cfg{} size {} align {}", dimn, w, h, depth, mips, f, s, cfg, t.size, t.alignment);
                        for p in &t.planes {
                            let mut l = p.layout.clone();
                            l.configure_xor(if cfg == 0 { PipeConfig::Pipes8Packers4 } else { PipeConfig::Pipes32Packers8 });
                            line += &format!(" | off {} ss {} sl {} blk {:?} ftm {} bf1 {}", p.offset, l.slice_size, l.slices, l.block, l.first_tail_mip, l.bytes_from(1));
                            let mut hsh: u64 = 1469598103934665603;
                            for (i, m) in l.mips.iter().enumerate() {
                                line += &format!(" [{} {} {} {} {} {} {} {:?}]", m.width, m.height, m.depth, m.pitch, m.rows, m.depth_pitch, m.offset, m.tail.map(|t| (t.offset, t.x, t.y)));
                                let zs = if dimn == Dimension::Tex3d { m.depth } else { l.slices.min(depth) };
                                let step = |n: u32| if n > 64 { n / 61 + 1 } else { 1 };
                                let mut z = 0; while z < zs { let mut y = 0; while y < m.height { let mut x = 0; while x < m.width {
                                    let v = match l.offset(i as u32, x, y, z) { Ok(v) => v, Err(_) => u64::MAX };
                                    hsh = (hsh ^ v).wrapping_mul(1099511628211);
                                    x += step(m.width); } y += step(m.height); } z += 1; }
                            }
                            line += &format!(" h {:x}", hsh);
                        }
                        println!("{}", line);
                        }
                    }
                }
            }
        }
    }
}
