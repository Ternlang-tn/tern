// binary: the same work as bench/std/tern/binary.tn, with the bytes crate (BufMut::put_* on a
// Vec<u8>, Buf::get_* on a &[u8]) and prost's varints (what protobuf in Rust uses), zigzag by
// hand as prost does. See that file for the workload.
use bytes::{Buf, BufMut};
use prost::encoding::{decode_varint, encode_varint};
use std::hint::black_box;
use std::time::Instant;

const N: usize = 100_000;
const M: usize = 500_000;
const REPS: usize = 20;

fn mops(n: usize, dt: f64) -> i64 { ((n * REPS) as f64 / dt / 1e6) as i64 }

fn put_fixed(a: &[u64]) -> Vec<u8> {
    let mut b: Vec<u8> = Vec::new();
    for &v in a {
        b.put_u16(v as u16);
        b.put_u32((v >> 16) as u32);
        b.put_u64_le(v);
        b.put_f64((v as i64 & 0xffff) as f64);
    }
    b
}

fn get_fixed(buf: &[u8]) -> i64 {
    let (mut a, mut b, mut c, mut d) = (0i64, 0i64, 0i64, 0i64);
    let mut p = 0usize;
    for _ in 0..N {
        a = a.wrapping_add(u16::from_be_bytes(buf[p..p + 2].try_into().unwrap()) as i64);
        b = b.wrapping_add(u32::from_be_bytes(buf[p + 2..p + 6].try_into().unwrap()) as i64);
        c = c.wrapping_add(u64::from_le_bytes(buf[p + 6..p + 14].try_into().unwrap()) as i64);
        if f64::from_be_bytes(buf[p + 14..p + 22].try_into().unwrap()) > 32768.0 {
            d += 1;
        }
        p += 22;
    }
    a.wrapping_add(b).wrapping_add(c).wrapping_add(d)
}

fn read_fixed(buf: &[u8]) -> i64 {
    let (mut a, mut b, mut c, mut d) = (0i64, 0i64, 0i64, 0i64);
    let mut s: &[u8] = buf;
    for _ in 0..N {
        if s.remaining() < 22 {
            panic!("short");
        }
        a = a.wrapping_add(s.get_u16() as i64);
        b = b.wrapping_add(s.get_u32() as i64);
        c = c.wrapping_add(s.get_u64_le() as i64);
        if s.get_f64() > 32768.0 {
            d += 1;
        }
    }
    a.wrapping_add(b).wrapping_add(c).wrapping_add(d)
}

fn get_mixed(enc: &[u8]) -> i64 {
    let mut s: i64 = 0;
    let mut b: &[u8] = enc;
    for _ in 0..M { s = s.wrapping_add(decode_varint(&mut b).unwrap() as i64); }
    s
}

fn get_small(enc: &[u8]) -> i64 {
    let mut s: i64 = 0;
    let mut b: &[u8] = enc;
    for _ in 0..M {
        let u = decode_varint(&mut b).unwrap();
        s += ((u >> 1) as i64) ^ -((u & 1) as i64);
    }
    s
}

fn main() {
    let runs = 5;
    let mut a: Vec<u64> = Vec::with_capacity(N);
    let mut x: u64 = 7;
    let step = |x: u64| x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
    for _ in 0..N { x = step(x); a.push(x); }
    let mut mixed: Vec<u64> = Vec::with_capacity(M);
    let mut small: Vec<i64> = Vec::with_capacity(M);
    for _ in 0..M {
        x = step(x);
        let sh = ((x >> 32) & 0xffffffff) % 64;
        mixed.push(if sh < 63 { ((x >> 1) & 0x7fffffffffffffff | (1 << 62)) >> (62 - sh) } else { x | (1 << 63) });
        small.push(((x >> 40) % 8000) as i64 - 4000);
    }
    let mut best = 1e9f64;
    let mut buf: Vec<u8> = Vec::new();
    for _ in 0..runs {
        let t = Instant::now();
        for _ in 0..REPS { buf = put_fixed(black_box(&a)); }
        best = best.min(t.elapsed().as_secs_f64());
    }
    println!("fixed_put_Mops {} {}", mops(N, best), buf.len());
    best = 1e9;
    let mut sum: i64 = 0;
    for _ in 0..runs {
        let t = Instant::now();
        for _ in 0..REPS { sum = sum.wrapping_add(get_fixed(black_box(&buf))); }
        best = best.min(t.elapsed().as_secs_f64());
    }
    println!("fixed_get_Mops {} {}", mops(N, best), sum);
    best = 1e9;
    sum = 0;
    for _ in 0..runs {
        let t = Instant::now();
        for _ in 0..REPS { sum = sum.wrapping_add(read_fixed(black_box(&buf))); }
        best = best.min(t.elapsed().as_secs_f64());
    }
    println!("fixed_reader_Mops {} {}", mops(N, best), sum);
    for kind in ["mixed", "small"] {
        best = 1e9;
        let mut enc: Vec<u8> = Vec::new();
        for _ in 0..runs {
            let t = Instant::now();
            for _ in 0..REPS {
                let mut b: Vec<u8> = Vec::new();
                if kind == "mixed" {
                    for &v in black_box(&mixed) { encode_varint(v, &mut b); }
                } else {
                    for &v in black_box(&small) { encode_varint(((v << 1) ^ (v >> 63)) as u64, &mut b); }
                }
                enc = b;
            }
            best = best.min(t.elapsed().as_secs_f64());
        }
        println!("varint_{}_put_Mops {} {}", kind, mops(M, best), enc.len());
        best = 1e9;
        sum = 0;
        for _ in 0..runs {
            let t = Instant::now();
            for _ in 0..REPS {
                sum = sum.wrapping_add(if kind == "mixed" { get_mixed(black_box(&enc)) } else { get_small(black_box(&enc)) });
            }
            best = best.min(t.elapsed().as_secs_f64());
        }
        println!("varint_{}_get_Mops {} {}", kind, mops(M, best), sum);
    }
}
