// The generics benchmark in Rust: the same binary min-heap and merge sort as
// bench/generics/generic.tn, generic over T: PartialOrd + Copy (monomorphized, like Tern).
struct Heap<T> {
    items: Vec<T>,
}

impl<T: PartialOrd + Copy> Heap<T> {
    fn push(&mut self, x: T) {
        self.items.push(x);
        let mut i = self.items.len() - 1;
        while i > 0 {
            let p = (i - 1) / 2;
            if self.items[p] <= self.items[i] {
                break;
            }
            self.items.swap(p, i);
            i = p;
        }
    }

    fn pop(&mut self) -> T {
        let top = self.items[0];
        let last = self.items.pop().unwrap();
        let n = self.items.len();
        if n > 0 {
            self.items[0] = last;
            let mut i = 0;
            loop {
                let l = 2 * i + 1;
                if l >= n {
                    break;
                }
                let mut c = l;
                if l + 1 < n && self.items[l + 1] < self.items[l] {
                    c = l + 1;
                }
                if self.items[i] <= self.items[c] {
                    break;
                }
                self.items.swap(c, i);
                i = c;
            }
        }
        top
    }
}

fn merge_sort<T: PartialOrd + Copy>(xs: &mut [T], tmp: &mut [T], lo: usize, hi: usize) {
    if hi - lo < 2 {
        return;
    }
    let mid = (lo + hi) / 2;
    merge_sort(xs, tmp, lo, mid);
    merge_sort(xs, tmp, mid, hi);
    let (mut i, mut j, mut k) = (lo, mid, lo);
    while i < mid && j < hi {
        if xs[j] < xs[i] {
            tmp[k] = xs[j];
            j += 1;
        } else {
            tmp[k] = xs[i];
            i += 1;
        }
        k += 1;
    }
    while i < mid {
        tmp[k] = xs[i];
        i += 1;
        k += 1;
    }
    while j < hi {
        tmp[k] = xs[j];
        j += 1;
        k += 1;
    }
    xs[lo..hi].copy_from_slice(&tmp[lo..hi]);
}

fn next(seed: &mut i64) -> i64 {
    *seed = ((seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407)) as u64 >> 1) as i64;
    *seed
}

fn main() {
    let n = 5_000_000;
    let mut seed: i64 = 42;
    let mut h = Heap { items: Vec::new() };
    for _ in 0..n {
        let s = next(&mut seed);
        h.push(s % 1_000_000_007);
    }
    let (mut check, mut prev, mut ordered) = (0i64, -1i64, true);
    for _ in 0..n {
        let v = h.pop();
        if v < prev {
            ordered = false;
        }
        prev = v;
        check = (check * 31 + v) % 1_000_000_007;
    }
    println!("heap {} {}", ordered, check);
    let m = 3_000_000;
    let mut fs: Vec<f64> = Vec::new();
    for _ in 0..m {
        let s = next(&mut seed);
        fs.push((s % 1_000_000) as f64 / 7.0);
    }
    let mut tmp = vec![0.0; m];
    merge_sort(&mut fs, &mut tmp, 0, m);
    let sorted = fs.windows(2).all(|w| w[0] <= w[1]);
    println!("sort {} {:?} {:?} {:?}", sorted, fs[0], fs[m / 2], fs[m - 1]);
}
