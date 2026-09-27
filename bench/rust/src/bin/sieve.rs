fn main() {
    let n = 200_000_000usize;
    let mut composite = vec![false; n + 1];
    let mut i = 2;
    while i * i <= n {
        if !composite[i] {
            let mut j = i * i;
            while j <= n {
                composite[j] = true;
                j += i;
            }
        }
        i += 1;
    }
    let count = composite[2..].iter().filter(|&&c| !c).count();
    println!("{}", count);
}
