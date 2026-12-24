//! Password hashing (Argon2id) and HMAC-signed login tokens.

use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use argon2::{Argon2, PasswordHasher, PasswordVerifier};
use hmac::{Hmac, KeyInit, Mac};
use sha2::Sha256;
use tokio::sync::Semaphore;

const TOKEN_TTL_SECS: u64 = 30 * 24 * 60 * 60;

/// Runs password hashing off the async threads, a few at a time: each one takes
/// about 19 MiB and tens of milliseconds, and must not starve redirects.
#[derive(Clone)]
pub struct Passwords {
    permits: Arc<Semaphore>,
    /// Checked when the email is unknown, so both failures take the same time.
    dummy: Arc<str>,
}

fn hash_now(password: &str) -> Result<String, String> {
    Argon2::default()
        .hash_password(password.as_bytes())
        .map(|h| h.to_string())
        .map_err(|e| e.to_string())
}

impl Passwords {
    pub fn new() -> Result<Self, String> {
        let cores = std::thread::available_parallelism().map_or(1, |n| n.get());
        Ok(Passwords {
            permits: Arc::new(Semaphore::new((cores / 2).max(1))),
            dummy: hash_now("not a real password")?.into(),
        })
    }

    async fn run<T: Send + 'static>(
        &self,
        f: impl FnOnce() -> T + Send + 'static,
    ) -> Result<T, String> {
        let permit = self
            .permits
            .clone()
            .acquire_owned()
            .await
            .map_err(|e| e.to_string())?;
        tokio::task::spawn_blocking(move || {
            // Held until the hash is done, even if the client goes away.
            let _permit = permit;
            f()
        })
        .await
        .map_err(|e| e.to_string())
    }

    pub async fn hash(&self, password: String) -> Result<String, String> {
        self.run(move || hash_now(&password)).await?
    }

    pub async fn verify(&self, password: String, hash: Option<String>) -> Result<bool, String> {
        let dummy = self.dummy.clone();
        self.run(move || {
            let stored = hash.as_deref().unwrap_or(&dummy);
            let matches = Argon2::default()
                .verify_password(password.as_bytes(), stored)
                .is_ok();
            matches && hash.is_some()
        })
        .await
    }
}

fn now() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_secs())
}

/// Tokens are `<user id>.<expiry>.<hex HMAC of the first two parts>`.
#[derive(Clone)]
pub struct Tokens {
    mac: Hmac<Sha256>,
}

impl Tokens {
    pub fn new(secret: &[u8]) -> Result<Self, String> {
        let mac = Hmac::<Sha256>::new_from_slice(secret).map_err(|e| e.to_string())?;
        Ok(Tokens { mac })
    }

    pub fn issue(&self, user_id: i64) -> String {
        self.sign(user_id, now() + TOKEN_TTL_SECS)
    }

    fn sign(&self, user_id: i64, expiry: u64) -> String {
        let payload = format!("{user_id}.{expiry}");
        let mut mac = self.mac.clone();
        mac.update(payload.as_bytes());
        let tag = mac.finalize().into_bytes();
        let hex: String = tag.iter().map(|b| format!("{b:02x}")).collect();
        format!("{payload}.{hex}")
    }

    /// The user id of a genuine, unexpired token.
    pub fn verify(&self, token: &str) -> Option<i64> {
        let (payload, hex) = token.rsplit_once('.')?;
        if hex.len() != 64 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            return None;
        }
        let mut tag = [0u8; 32];
        for (i, byte) in tag.iter_mut().enumerate() {
            *byte = u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).ok()?;
        }
        let mut mac = self.mac.clone();
        mac.update(payload.as_bytes());
        mac.verify_slice(&tag).ok()?;
        let (user_id, expiry) = payload.split_once('.')?;
        if expiry.parse::<u64>().ok()? <= now() {
            return None;
        }
        user_id.parse().ok()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tokens_reject_tampering_expiry_and_other_secrets() {
        let t = Tokens::new(b"secret").unwrap();
        let token = t.issue(42);
        assert_eq!(t.verify(&token), Some(42));
        assert_eq!(t.verify(&token.replacen("42", "43", 1)), None);
        assert_eq!(t.verify(&t.sign(42, now() - 1)), None);
        assert_eq!(Tokens::new(b"other").unwrap().verify(&token), None);
        for junk in ["", ".", "a.b.c", "1.2.é"] {
            assert_eq!(t.verify(junk), None);
        }
    }
}
