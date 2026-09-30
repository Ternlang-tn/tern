enum Expr { Num(i64), Bin(u8, Box<Expr>, Box<Expr>) }

fn gen(d: u32, x: &mut u64) -> String {
    *x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
    if d == 0 { return ((*x >> 33) % 100).to_string(); }
    let op = ["+", "-", "*"][((*x >> 40) % 3) as usize];
    let a = gen(d - 1, x);
    let b = gen(d - 1, x);
    format!("({a}{op}{b})")
}

fn parse(s: &[u8], i: &mut usize) -> Expr {
    if s[*i] == b'(' {
        *i += 1;
        let a = parse(s, i);
        let op = s[*i];
        *i += 1;
        let b = parse(s, i);
        *i += 1;
        return Expr::Bin(op, Box::new(a), Box::new(b));
    }
    let mut n = 0i64;
    while *i < s.len() && s[*i].is_ascii_digit() { n = n * 10 + (s[*i] - b'0') as i64; *i += 1; }
    Expr::Num(n)
}

fn eval(e: &Expr) -> i64 {
    match e {
        Expr::Num(v) => *v,
        Expr::Bin(op, a, b) => {
            let (x, y) = (eval(a), eval(b));
            match op { b'+' => x.wrapping_add(y), b'-' => x.wrapping_sub(y), _ => x.wrapping_mul(y) }
        }
    }
}

fn main() {
    let mut x: u64 = 1;
    let texts: Vec<String> = (0..200).map(|_| gen(10, &mut x)).collect();
    let mut check: i64 = 0;
    for _ in 0..5 {
        for t in &texts { let mut i = 0; check = check.wrapping_add(eval(&parse(t.as_bytes(), &mut i))); }
    }
    println!("{check}");
}
