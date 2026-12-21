//! Zooms the real screen: it asks first. Run with DESKLOUPE_LIB_DIR set at build
//! time and deskloupe.dll next to the executable (or on PATH).
use deskloupe::{Config, Engine, PanMode};
use std::{io::BufRead, thread, time::Duration};

fn main() {
    println!("DeskLoupe {}", deskloupe::version());
    let cfg = Config::default().max_zoom(10.0).zoom_response(0.2).pan_mode(PanMode::Proportional);
    let eng = Engine::with_log(cfg, Some(|l: &str| println!("[log] {l}"))).expect("create");
    println!("Press Enter to zoom in 2x for three seconds...");
    let mut s = String::new();
    std::io::stdin().lock().read_line(&mut s).ok();
    eng.zoom_to(2.0);
    for _ in 0..6 {
        thread::sleep(Duration::from_millis(500));
        println!("zoom={:.2} active={}", eng.zoom(), eng.is_active());
    }
    eng.reset();
    thread::sleep(Duration::from_secs(1));
    println!("{:?}", eng.stats());
}
