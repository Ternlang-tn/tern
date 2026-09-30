use serde::{Deserialize, Serialize};
use std::collections::HashMap;

#[derive(Deserialize, Default)]
struct Order { item: String, qty: i64, #[allow(dead_code)] note: String }
#[derive(Serialize)]
struct Reply { ok: bool, route: String, total: i64, items: Vec<String> }

fn main() {
    let req = "POST /api/orders/42 HTTP/1.1\r\nHost: shop.example\r\nContent-Type: application/json\r\nX-Request-Id: abc123\r\n\r\n{\"item\":\"widget\",\"qty\":3,\"note\":\"gift wrap\"}";
    let (head, body) = req.split_once("\r\n\r\n").unwrap();
    let mut lines = head.split("\r\n");
    let first: Vec<&str> = lines.next().unwrap().split(' ').collect();
    let mut headers: HashMap<String, String> = HashMap::new();
    for l in lines { let (k, v) = l.split_once(": ").unwrap(); headers.insert(k.to_lowercase(), v.to_string()); }
    let path: Vec<&str> = first[1].split('/').collect();
    let mut route = "not_found";
    if first[0] == "POST" && path.len() == 4 && path[2] == "orders" { route = "create_order"; }
    let o: Order = serde_json::from_str(body).unwrap_or_else(|_| { route = "bad_request"; Order::default() });
    let r = Reply { ok: true, route: route.into(), total: o.qty * 1250 + path[3].parse::<i64>().unwrap_or(0),
                    items: vec![o.item, headers.get("x-request-id").cloned().unwrap_or_default()] };
    println!("{}", serde_json::to_string(&r).unwrap());
}
