// The Rust version of tern_lib.tn, exported with the C ABI.
use std::ffi::CStr;
use std::os::raw::c_char;

#[no_mangle]
pub extern "C" fn step(acc: i64, i: i64) -> i64 { acc.wrapping_mul(31).wrapping_add(i).wrapping_add(7) }

#[no_mangle]
pub extern "C" fn count_char(s: *const c_char, c: *const c_char) -> i64 {
    let s = unsafe { CStr::from_ptr(s) }.to_str().unwrap_or("");
    let c = unsafe { CStr::from_ptr(c) }.to_str().unwrap_or("");
    s.chars().filter(|ch| { let mut b = [0u8; 4]; ch.encode_utf8(&mut b) == c }).count() as i64
}
