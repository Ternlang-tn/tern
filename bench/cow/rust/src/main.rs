// Copy-on-write benchmark, Rust side. Two versions of each workload:
//   clone:  the obvious code, `ring[i] = state.clone()` (a deep copy per snapshot)
//   rc:     structural sharing like Tern's, Rc + Rc::make_mut (copies only what is written)
// Maps use FxHash (rustc-hash) and the allocator is mimalloc: std's SipHash and system
// malloc would make Rust look slower than it is (Tern ships its own allocator).
use rustc_hash::FxHashMap;
use std::rc::Rc;

#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

type FxMap = FxHashMap<i64, i64>;
// insertion-ordered, like Tern's maps (and Python's dicts): entries in order plus an index
type OrdMap = indexmap::IndexMap<i64, i64, rustc_hash::FxBuildHasher>;

fn next(x: u64) -> u64 { x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407) }
fn pick(x: u64, n: usize) -> usize { ((x >> 33) % n as u64) as usize }

fn flat_sum(ring: &[&[i64]]) -> i64 {
    let mut total = 0i64;
    for s in ring { for (i, v) in s.iter().enumerate() { total = total.wrapping_add(v * (i % 7 + 1) as i64); } }
    total
}

fn flat_clone() -> i64 {
    let n = 200000;
    let mut state = vec![0i64; n];
    let mut ring: Vec<Vec<i64>> = vec![Vec::new(); 8];
    let mut x = 1u64;
    for step in 0..2000 {
        for k in 0..16 { x = next(x); state[pick(x, n)] += (step + k) as i64; }
        ring[step % 8] = state.clone();
    }
    flat_sum(&ring.iter().map(|v| v.as_slice()).collect::<Vec<_>>())
}

fn flat_rc() -> i64 {
    let n = 200000;
    let mut state = Rc::new(vec![0i64; n]);
    let mut ring: Vec<Rc<Vec<i64>>> = vec![Rc::new(Vec::new()); 8];
    let mut x = 1u64;
    for step in 0..2000 {
        let s = Rc::make_mut(&mut state);
        for k in 0..16 { x = next(x); s[pick(x, n)] += (step + k) as i64; }
        ring[step % 8] = state.clone();
    }
    flat_sum(&ring.iter().map(|v| v.as_slice()).collect::<Vec<_>>())
}

fn grid_sum<R: AsRef<[i64]>>(ring: &[Vec<R>]) -> i64 {
    let mut total = 0i64;
    for g in ring {
        for (r, row) in g.iter().enumerate() {
            for (c, v) in row.as_ref().iter().enumerate() { total = total.wrapping_add(v * ((r + c) % 7 + 1) as i64); }
        }
    }
    total
}

fn rows_clone() -> i64 {
    let n = 1000;
    let mut grid = vec![vec![0i64; n]; n];
    let mut ring: Vec<Vec<Vec<i64>>> = vec![Vec::new(); 8];
    let mut x = 1u64;
    for step in 0..2000 {
        x = next(x);
        grid[pick(x, n)][((x >> 13) % n as u64) as usize] += step as i64;
        ring[step % 8] = grid.clone();
    }
    grid_sum(&ring)
}

fn rows_rc() -> i64 {
    let n = 1000;
    let mut grid: Rc<Vec<Rc<Vec<i64>>>> = Rc::new((0..n).map(|_| Rc::new(vec![0i64; n])).collect());
    let mut ring: Vec<Rc<Vec<Rc<Vec<i64>>>>> = vec![Rc::new(Vec::new()); 8];
    let mut x = 1u64;
    for step in 0..2000 {
        x = next(x);
        let g = Rc::make_mut(&mut grid);
        let row = Rc::make_mut(&mut g[pick(x, n)]);
        row[((x >> 13) % n as u64) as usize] += step as i64;
        ring[step % 8] = grid.clone();
    }
    let plain: Vec<Vec<&[i64]>> = ring.iter().map(|g| g.iter().map(|r| r.as_slice()).collect()).collect();
    grid_sum(&plain)
}

fn map_setup() -> (FxMap, Vec<i64>) {
    let n = 100000;
    let mut state = FxMap::default();
    let mut keys = Vec::with_capacity(n);
    for i in 0..n as i64 { let k = i * 7919 % 1000003; state.insert(k, i); keys.push(k); }
    (state, keys)
}

fn map_sum<'a>(ring: impl Iterator<Item = &'a FxMap>) -> i64 {
    let mut total = 0i64;
    for m in ring { for (k, v) in m { total = total.wrapping_add(v * (k % 7 + 1)); } }
    total
}

fn map_clone() -> i64 {
    let (mut state, keys) = map_setup();
    let mut ring: Vec<FxMap> = vec![FxMap::default(); 4];
    let mut x = 1u64;
    for step in 0..300 {
        for k in 0..16 { x = next(x); *state.get_mut(&keys[pick(x, keys.len())]).unwrap() += (step + k) as i64; }
        ring[step % 4] = state.clone();
    }
    map_sum(ring.iter())
}

fn map_rc() -> i64 {
    let (s0, keys) = map_setup();
    let mut state = Rc::new(s0);
    let mut ring: Vec<Rc<FxMap>> = vec![Rc::new(FxMap::default()); 4];
    let mut x = 1u64;
    for step in 0..300 {
        let s = Rc::make_mut(&mut state);
        for k in 0..16 { x = next(x); *s.get_mut(&keys[pick(x, keys.len())]).unwrap() += (step + k) as i64; }
        ring[step % 4] = state.clone();
    }
    map_sum(ring.iter().map(|m| m.as_ref()))
}

fn map_ordered() -> i64 {
    let n = 100000;
    let mut state = OrdMap::default();
    let mut keys = Vec::with_capacity(n);
    for i in 0..n as i64 { let k = i * 7919 % 1000003; state.insert(k, i); keys.push(k); }
    let mut ring: Vec<OrdMap> = vec![OrdMap::default(); 4];
    let mut x = 1u64;
    for step in 0..300 {
        for k in 0..16 { x = next(x); *state.get_mut(&keys[pick(x, keys.len())]).unwrap() += (step + k) as i64; }
        ring[step % 4] = state.clone();
    }
    let mut total = 0i64;
    for m in &ring { for (k, v) in m { total = total.wrapping_add(v * (k % 7 + 1)); } }
    total
}

fn main() {
    let which = std::env::args().nth(1).unwrap_or_else(|| "flat".into());
    let r = match which.as_str() {
        "flat" => flat_clone(), "flat-rc" => flat_rc(),
        "rows" => rows_clone(), "rows-rc" => rows_rc(),
        "map" => map_clone(), "map-rc" => map_rc(), "map-ordered" => map_ordered(),
        _ => { eprintln!("usage: cow flat|flat-rc|rows|rows-rc|map|map-rc"); std::process::exit(1) }
    };
    println!("{}", r);
}
