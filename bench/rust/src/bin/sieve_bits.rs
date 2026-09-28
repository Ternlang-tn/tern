// sieve.rs with a hand-rolled bit vector (one bit per number), the same layout as Tern's [bool].
fn main() {
    let n = 200_000_000usize;
    let mut bits = vec![0u64; n / 64 + 1];
    let mut i = 2;
    while i * i <= n {
        if bits[i >> 6] & (1 << (i & 63)) == 0 {
            let mut j = i * i;
            while j <= n {
                bits[j >> 6] |= 1 << (j & 63);
                j += i;
            }
        }
        i += 1;
    }
    let mut count = 0usize;
    for k in 2..=n {
        if bits[k >> 6] & (1 << (k & 63)) == 0 {
            count += 1;
        }
    }
    println!("{}", count);
}
