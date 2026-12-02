// Reference output for tools/xtexture_*test.cpp: build as an example of a crate holding VIctory's
// crates/victory-formats/src/texture.rs as `vtex::texture`, run, and diff with the C++ output.
use vtex::texture::*;
fn main() {
    let formats = [10u32, 28, 49, 61, 71, 77, 98, 2];
    let swz = [0u32, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 24, 25, 26, 27];
    for &(dimn, depth) in &[(Dimension::Tex2d, 1u32), (Dimension::Tex2d, 3), (Dimension::Tex3d, 5)] {
    for &(w, h) in &[(7u32, 3u32), (100, 37), (256, 128), (300, 70)] {
    for &f in &formats { for &s in &swz { for &mips in &[1u32, 0] {
        let d = TextureDesc { dimension: dimn, width: w, height: h, depth_or_array: depth, mips, format: f, samples: 1, swizzle: Swizzle(s) };
        let Ok(t) = Texture::new(&d) else { continue };
        let mut l = t.planes[0].layout.clone();
        l.configure_xor(PipeConfig::Pipes32Packers8);
        let tiled: Vec<u8> = (0..l.size as usize).map(|i| ((i as u64).wrapping_mul(2654435761) >> 7) as u8).collect();
        let n = l.desc.element_bytes as usize;
        let mut hsh: u64 = 1469598103934665603;
        let nsl = if dimn == Dimension::Tex3d { 1 } else { depth };
        for mip in 0..l.mips.len() as u32 { for sl in 0..nsl {
            let m = l.mips[mip as usize];
            let rp = m.width as usize * n + 3; let dp = rp * m.height as usize;
            let mut lin = vec![0u8; dp * m.depth as usize];
            let r = l.detile(&tiled, mip, sl, &mut lin, rp, dp);
            hsh = (hsh ^ (r.is_ok() as u64)).wrapping_mul(1099511628211);
            for b in &lin { hsh = (hsh ^ *b as u64).wrapping_mul(1099511628211); }
            // tile back into zeroed memory, hash
            let mut back = vec![0u8; l.size as usize];
            let r2 = l.tile(&mut back, mip, sl, &lin, rp, dp);
            hsh = (hsh ^ (r2.is_ok() as u64)).wrapping_mul(1099511628211);
            for b in &back { hsh = (hsh ^ *b as u64).wrapping_mul(1099511628211); }
        }}
        println!("{:?} {} {} {} {} {} {} {:x}", dimn, w, h, depth, f, s, mips, hsh);
    }}}}}
}
