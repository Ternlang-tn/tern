fn main() {
    let out = std::env::var("OUT_DIR").unwrap();
    let st = std::process::Command::new("cc").args(["-O3", "-c", "../cside.c", "-o"]).arg(format!("{out}/cside.o")).status().unwrap();
    assert!(st.success());
    let st = std::process::Command::new("ar").args(["rcs"]).arg(format!("{out}/libcside.a")).arg(format!("{out}/cside.o")).status().unwrap();
    assert!(st.success());
    println!("cargo:rustc-link-search=native={out}");
    println!("cargo:rustc-link-lib=static=cside");
    println!("cargo:rerun-if-changed=../cside.c");
}
