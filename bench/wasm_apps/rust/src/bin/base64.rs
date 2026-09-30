use base64::{engine::general_purpose::STANDARD, Engine};

fn main() {
    let data: Vec<u8> = (0..3000000u64).map(|i| (i.wrapping_mul(2654435761) >> 24) as u8).collect();
    let mut check: i64 = 0;
    for round in 0..20usize {
        let enc = STANDARD.encode(&data);
        let dec = STANDARD.decode(&enc).unwrap();
        check += enc.len() as i64 + dec.len() as i64 + dec[round * 1000] as i64;
    }
    println!("{check}");
}
