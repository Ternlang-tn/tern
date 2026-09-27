// Rust calling C: the same calls as tern_call.tn.
use std::ffi::CString;
extern "C" {
    fn mix(acc: i64, i: i64) -> i64;
    fn len_of(s: *const std::os::raw::c_char) -> i64;
}
fn main() {
    let mut acc: i64 = 0;
    for i in 0..200_000_000i64 {
        acc = unsafe { mix(acc, i) };
    }
    let s = String::from("hello from tern");
    let mut n: i64 = 0;
    for _ in 0..5_000_000 {
        let c = CString::new(s.as_str()).unwrap();      // what a Rust String needs to become a C string
        n += unsafe { len_of(c.as_ptr()) };
    }
    println!("{} {}", acc, n);
}
