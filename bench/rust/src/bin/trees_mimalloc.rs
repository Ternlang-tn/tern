// trees.rs with mimalloc, a fast drop-in allocator many Rust projects use.
#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

use rayon::prelude::*;

struct Tree { kids: Option<Box<[Tree; 2]>> }

fn make(depth: u32) -> Tree {
    if depth == 0 { return Tree { kids: None }; }
    Tree { kids: Some(Box::new([make(depth - 1), make(depth - 1)])) }
}

fn check(t: &Tree) -> i64 {
    match &t.kids {
        None => 1,
        Some(k) => 1 + check(&k[0]) + check(&k[1]),
    }
}

fn main() {
    let n = 21u32;
    println!("stretch tree of depth {} check: {}", n + 1, check(&make(n + 1)));
    let long_lived = make(n);
    let count = (n - 4) / 2 + 1;
    let results: Vec<i64> = (0..count).into_par_iter().map(|k| {
        let depth = 4 + 2 * k;
        (0..1u64 << (n - depth + 4)).map(|_| check(&make(depth))).sum()
    }).collect();
    for k in 0..count {
        let depth = 4 + 2 * k;
        println!("{} trees of depth {} check: {}", 1u64 << (n - depth + 4), depth, results[k as usize]);
    }
    println!("long lived tree of depth {} check: {}", n, check(&long_lived));
}
