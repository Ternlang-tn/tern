// heap, priority queue, deque and bitset: the same work as bench/std/tern/collections.tn, with
// std's BinaryHeap (Reverse for smallest first) and VecDeque, and the fixedbitset crate.
use fixedbitset::FixedBitSet;
use std::cmp::Reverse;
use std::collections::{BinaryHeap, VecDeque};
use std::time::Instant;

fn ms(t: Instant) -> u128 {
    t.elapsed().as_micros() / 100
}

fn main() {
    let t = Instant::now();
    let mut h = BinaryHeap::new();
    let mut x: i64 = 1;
    for _ in 0..2_000_000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        h.push(Reverse(((x as u64) >> 33) as i64 & 0xffffff));
    }
    let (mut sum, mut prev, mut ordered) = (0i64, -1i64, true);
    while let Some(Reverse(v)) = h.pop() {
        if v < prev {
            ordered = false;
        }
        prev = v;
        sum += v;
    }
    println!("heap_ms {} {}", ms(t), sum);
    let n: i64 = 1000;
    let mut wt = vec![0i64; (n * n) as usize];
    for w in wt.iter_mut() {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        *w = 1 + (((x as u64) >> 33) as i64 & 0x7fffffff) % 9;
    }
    let t = Instant::now();
    let mut dist = vec![1i64 << 62; (n * n) as usize];
    let mut q = BinaryHeap::new();
    dist[0] = 0;
    q.push(Reverse((0i64, 0i64)));
    while let Some(Reverse((d, u))) = q.pop() {
        if d > dist[u as usize] {
            continue;
        }
        let (r, c) = (u / n, u % n);
        for k in 0..4 {
            let v = match k {
                0 if r > 0 => u - n,
                1 if r < n - 1 => u + n,
                2 if c > 0 => u - 1,
                3 if c < n - 1 => u + 1,
                _ => -1,
            };
            if v >= 0 && d + wt[v as usize] < dist[v as usize] {
                dist[v as usize] = d + wt[v as usize];
                q.push(Reverse((dist[v as usize], v)));
            }
        }
    }
    println!("dijkstra_ms {} {}", ms(t), dist[(n * n - 1) as usize]);
    let t = Instant::now();
    let mut dq = VecDeque::new();
    let mut acc: i64 = 0;
    for i in 0..20_000_000i64 {
        dq.push_back(i);
        if i % 16 == 0 {
            dq.push_front(i);
        }
        if dq.len() > 1000 {
            acc += dq.pop_front().unwrap();
        }
    }
    println!("deque_ms {} {}", ms(t), acc + dq.len() as i64);
    let t = Instant::now();
    let lim = 100_000_000usize;
    let mut comp = FixedBitSet::with_capacity(lim + 1);
    let mut i = 2;
    while i * i <= lim {
        if !comp.contains(i) {
            let mut j = i * i;
            while j <= lim {
                comp.insert(j);
                j += i;
            }
        }
        i += 1;
    }
    let primes = (lim + 1 - comp.count_ones(..) - 2) as i64;
    let mut psum: i64 = 0;
    for p in 2..=lim {
        if !comp.contains(p) {
            psum += p as i64;
        }
    }
    println!("sieve_ms {} {} {} {}", ms(t), primes, psum, ordered);
}
