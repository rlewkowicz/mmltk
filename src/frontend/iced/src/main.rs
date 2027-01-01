/// Start the browser application and propagate Iced initialization errors.
#[cfg(target_arch = "wasm32")]
fn main() -> iced::Result {
    mmltk_browser_app::run()
}

/// Provide an inert native entry point for non-WebAssembly targets.
#[cfg(not(target_arch = "wasm32"))]
fn main() {}
