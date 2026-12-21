//! Headless smoke test: creates and destroys an engine. Never zooms anything.
use deskloupe::{Config, Engine};

fn main() {
    let v = deskloupe::version();
    assert!(!v.is_empty(), "empty version");
    let eng = Engine::new(Config::default()).expect("dl_create");
    assert!((eng.zoom() - 1.0).abs() < 1e-6, "idle zoom should be 1");
    assert!(!eng.is_active(), "engine should be idle");
    #[cfg(feature = "stats")]
    {
        let s = eng.stats().expect("dl_get_stats");
        assert!(!s.active);
    }
    drop(eng);
    println!("rust smoke ok (version {v})");
}
