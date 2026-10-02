use argon2::{Algorithm, Argon2, Params, Version};
use hmac::{Hmac, Mac};
use sha2::{Digest, Sha256, Sha512};
use std::time::Instant;

fn main() {
    let big = "abcdefgh".repeat(8 * 1024 * 1024).into_bytes();
    let t = Instant::now();
    let mut d = [0u8; 32];
    for _ in 0..4 {
        d = Sha256::digest(&big).into();
    }
    let dt = t.elapsed().as_secs_f64();
    println!("sha256_MBps {} {}", (256.0 / dt) as i64, &hex::encode(d)[..8]);
    let t = Instant::now();
    let mut d5 = [0u8; 64];
    for _ in 0..4 {
        d5 = Sha512::digest(&big).into();
    }
    let dt = t.elapsed().as_secs_f64();
    println!("sha512_MBps {} {}", (256.0 / dt) as i64, &hex::encode(d5)[..8]);

    let msg = vec![b'x'; 64];
    let key = vec![b'k'; 32];
    let t = Instant::now();
    let mut acc = 0u64;
    for i in 0..1000000 {
        let mut m = Hmac::<Sha256>::new_from_slice(&key).unwrap();
        m.update(&msg);
        acc += m.finalize().into_bytes()[i % 32] as u64;
    }
    println!("hmac64_ns {} {}", (t.elapsed().as_secs_f64() * 1000.0) as i64, acc);

    let a = Argon2::new(Algorithm::Argon2id, Version::V0x13, Params::new(19456, 2, 1, Some(32)).unwrap());
    let t = Instant::now();
    let mut h = [0u8; 32];
    for _ in 0..20 {
        a.hash_password_into(b"password", b"somesalt12345678", &mut h).unwrap();
    }
    println!("argon2id_ms {} {}", (t.elapsed().as_secs_f64() * 1000.0 / 20.0 * 10.0) as i64, &hex::encode(h)[..8]);

    let t = Instant::now();
    let mut k = [0u8; 32];
    pbkdf2::pbkdf2_hmac::<Sha256>(b"password", b"somesalt", 600000, &mut k);
    println!("pbkdf2_600k_ms {} {}", (t.elapsed().as_secs_f64() * 1000.0 * 10.0) as i64, &hex::encode(k)[..8]);

    {
        use chacha20poly1305::{aead::{Aead, KeyInit}, ChaCha20Poly1305, Nonce};
        let cipher = ChaCha20Poly1305::new_from_slice(&[b'k'; 32]).unwrap();
        let nonce = Nonce::from_slice(&[b'n'; 12]);
        let msg = "abcdefgh".repeat(131072);
        let t = std::time::Instant::now();
        let mut sealed = Vec::new();
        for _ in 0..64 {
            sealed = cipher.encrypt(nonce, msg.as_bytes()).unwrap();
        }
        let dt = t.elapsed().as_secs_f64();
        println!("chacha20poly1305_MBps {} {}", (64.0 / dt) as i64, &hex::encode(&sealed[sealed.len() - 16..])[..8]);
    }
}
