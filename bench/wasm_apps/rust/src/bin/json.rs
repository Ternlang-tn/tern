use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize)]
struct User { id: i64, name: String, email: String, tags: Vec<String>, active: bool }

fn main() {
    let users: Vec<User> = (0..100000i64).map(|i| User {
        id: i, name: format!("user{i}"), email: format!("user{i}@example.com"),
        tags: vec![format!("t{}", i % 10), format!("g{}", i % 7)], active: i % 3 == 0,
    }).collect();
    let mut check: i64 = 0;
    for _ in 0..5 {
        let text = serde_json::to_string(&users).unwrap();
        let back: Vec<User> = serde_json::from_str(&text).unwrap();
        check += text.len() as i64;
        for u in &back {
            check += u.id + u.name.len() as i64 + u.tags.len() as i64 + u.active as i64;
        }
    }
    println!("{check}");
}
