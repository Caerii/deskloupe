// Links deskloupe.dll's import library. Set DESKLOUPE_LIB_DIR to the directory
// that contains deskloupe.lib (built with -DDESKLOUPE_SHARED=ON).
fn main() {
    println!("cargo:rerun-if-env-changed=DESKLOUPE_LIB_DIR");
    if let Ok(dir) = std::env::var("DESKLOUPE_LIB_DIR") {
        println!("cargo:rustc-link-search=native={}", dir);
    }
    println!("cargo:rustc-link-lib=dylib=deskloupe");
}
