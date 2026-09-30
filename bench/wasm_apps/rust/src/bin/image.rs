fn main() {
    let (w, h) = (1024usize, 1024usize);
    let mut px: Vec<u8> = (0..w * h * 4).map(|i| (((i as u64).wrapping_mul(2654435761) >> 24) & 255) as u8).collect();
    let mut gray = vec![0u8; w * h];
    let mut out = vec![0u8; w * h];
    let mut check: i64 = 0;
    for round in 0..10 {
        for i in 0..w * h {
            gray[i] = ((px[i * 4] as u32 * 77 + px[i * 4 + 1] as u32 * 150 + px[i * 4 + 2] as u32 * 29) >> 8) as u8;
        }
        for y in 1..h - 1 {
            for x in 1..w - 1 {
                let mut s = 0u32;
                for dy in [-1i64, 0, 1] {
                    let r = ((y as i64 + dy) as usize) * w + x;
                    s += gray[r - 1] as u32 + gray[r] as u32 + gray[r + 1] as u32;
                }
                out[y * w + x] = (s / 9) as u8;
            }
        }
        for i in 0..w * h { check += out[i] as i64; }
        px[round] = px[round].wrapping_add(1);
    }
    println!("{check}");
}
