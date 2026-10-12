// HTML templates: the same work as bench/std/tern/html.tn, with the handlebars crate (the
// same template syntax) and serde.
use handlebars::Handlebars;
use serde::Serialize;
use std::time::Instant;

#[derive(Serialize)]
struct User {
    id: i64,
    name: String,
    email: String,
    admin: bool,
    score: f64,
    tags: Vec<String>,
}

#[derive(Serialize)]
struct Page {
    title: String,
    users: Vec<User>,
}

#[derive(Serialize)]
struct Hello {
    name: String,
    n: i64,
}

const PAGE: &str = r#"<!doctype html>
<html><head><title>{{title}}</title></head>
<body>
<h1>{{title}}</h1>
<table>
{{#each users}}<tr class="{{#if admin}}admin{{else}}user{{/if}}">
  <td>{{@index}}</td><td>{{id}}</td><td>{{name}}</td><td><a href="/u/{{id}}">{{email}}</a></td>
  <td>{{score}}</td><td>{{#each tags}}<span>{{this}}</span>{{/each}}</td>
</tr>
{{/each}}</table>
</body></html>
"#;

struct Rng(i64);
impl Rng {
    fn next(&mut self) -> i64 {
        self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        ((self.0 as u64) >> 33) as i64 & 0x7fffffff
    }
}

fn page(n: i64) -> Page {
    let mut x = Rng(7);
    let names = ["Ada", "Bob <b>", "Chloé", "D'Arcy", "Eve & Mallory", "Frank \"Fr\"", "Grace", "Heinrich Müller"];
    let langs = ["go", "rust", "c++", "<tern>", "web"];
    let mut users = Vec::new();
    for i in 0..n {
        let mut tags = Vec::new();
        let k = x.next() % 4;
        for _ in 0..k {
            tags.push(langs[(x.next() % 5) as usize].to_string());
        }
        let name = names[(x.next() % 8) as usize];
        let admin = x.next() % 5 == 0;
        let score = (x.next() % 10000) as f64 / 100.0;
        users.push(User { id: i + 1000, name: name.to_string(), email: name.to_lowercase().replace(' ', ".") + "@example.com", admin, score, tags });
    }
    Page { title: "Users & friends".to_string(), users }
}

fn text() -> String {
    let parts = ["plain words here ", "a < b ", "Tom & Jerry ", "\"quoted\" ", "it's ", "long run of ordinary text without anything special in it at all ", "é ü "];
    let mut x = Rng(3);
    let mut s = String::new();
    while s.len() < 1 << 20 {
        s.push_str(parts[(x.next() % 7) as usize]);
    }
    s
}

fn main() {
    let p = page(1000);
    let mut hb = Handlebars::new();
    hb.register_template_string("page", PAGE).unwrap();
    hb.register_template_string("small", "<p>Hello {{name}}, you have {{n}} messages</p>").unwrap();
    let runs = 300;
    let mut sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        sum += hb.render("page", &p).unwrap().len();
    }
    println!("page_us {} {}", t.elapsed().as_micros() / runs as u128, sum);
    let n = 1_000_000;
    sum = 0;
    let t = Instant::now();
    for i in 0..n {
        sum += hb.render("small", &Hello { name: "Ada <3".to_string(), n: i % 10 }).unwrap().len();
    }
    println!("small_ns {} {}", t.elapsed().as_nanos() / n as u128, sum);
    let s = text();
    sum = 0;
    let t = Instant::now();
    for _ in 0..300 {
        sum += handlebars::html_escape(&s).len();
    }
    println!("escape_MBps {} {}", ((s.len() * 300) as f64 / t.elapsed().as_secs_f64() / 1e6) as u64, sum);
}
