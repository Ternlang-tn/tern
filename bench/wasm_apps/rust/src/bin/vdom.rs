struct Attr { key: String, value: String }
struct Node { tag: String, attrs: Vec<Attr>, text: String, kids: Vec<Node> }

fn node(tag: &str, attrs: Vec<Attr>, text: String, kids: Vec<Node>) -> Node {
    Node { tag: tag.to_string(), attrs, text, kids }
}
fn attr(k: &str, v: String) -> Attr { Attr { key: k.to_string(), value: v } }

fn item(i: i64, gen: i64) -> Node {
    let label = if i % 10 == gen % 10 { format!("item {i} (updated {gen})") } else { format!("item {i}") };
    node("li", vec![attr("class", "row".into()), attr("data-id", i.to_string())], String::new(), vec![
        node("span", vec![], label, vec![]),
        node("button", vec![attr("onclick", "remove".into())], "x".into(), vec![])])
}

fn page(gen: i64) -> Node {
    let items = (0..2000).map(|i| item(i, gen)).collect();
    node("div", vec![attr("id", "app".into())], String::new(),
         vec![node("h1", vec![], "Todo".into(), vec![]), node("ul", vec![], String::new(), items)])
}

fn render(n: &Node, out: &mut String) {
    out.push('<'); out.push_str(&n.tag);
    for a in &n.attrs { out.push(' '); out.push_str(&a.key); out.push_str("=\""); out.push_str(&a.value); out.push('"'); }
    out.push('>'); out.push_str(&n.text);
    for k in &n.kids { render(k, out); }
    out.push_str("</"); out.push_str(&n.tag); out.push('>');
}

fn diff(a: &Node, b: &Node) -> i64 {
    if a.tag != b.tag || a.text != b.text || a.attrs.len() != b.attrs.len() || a.kids.len() != b.kids.len() { return 1; }
    a.kids.iter().zip(&b.kids).map(|(x, y)| diff(x, y)).sum()
}

fn main() {
    let mut check = 0i64;
    let mut prev = page(0);
    for gen in 1..51 {
        let cur = page(gen);
        let mut html = String::new();
        render(&cur, &mut html);
        check += html.len() as i64 + diff(&prev, &cur);
        prev = cur;
    }
    println!("{check}");
}
