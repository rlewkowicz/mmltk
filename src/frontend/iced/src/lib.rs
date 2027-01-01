/// Iced application lifecycle, message routing and workflow coordination.
#[cfg(any(target_arch = "wasm32", test))]
mod app;
/// Typed conversions to and from native application payloads.
pub mod application_codec;
#[cfg(any(target_arch = "wasm32", test))]
mod decoration;
/// Application palette and shared Fluent widget styles.
#[cfg(any(target_arch = "wasm32", test))]
mod fluent_theme;
#[allow(non_snake_case, non_upper_case_globals, unused_mut, unused_variables)]
pub mod generated;
#[cfg(any(target_arch = "wasm32", test))]
mod gui_inspector;
/// Optional integration scenarios and observations of the running application.
#[cfg(any(target_arch = "wasm32", test))]
mod integration_control;
/// Events routed through the top-level application reducer.
#[cfg(any(target_arch = "wasm32", test))]
mod message;
/// Presentation samples and their WebGPU drawing lifecycle.
#[cfg(any(target_arch = "wasm32", test))]
mod presentation_surface;
pub mod protocol;
#[cfg(any(target_arch = "wasm32", test))]
mod studio;
#[cfg(test)]
mod test_support;
/// Browser peer subscription and message transport configuration.
#[cfg(any(target_arch = "wasm32", test))]
mod transport;
/// Outbound queue access and connection state for application requests.
#[cfg(any(target_arch = "wasm32", test))]
mod transport_connection;
/// Retained workspace components and presentation of application state.
#[cfg(any(target_arch = "wasm32", test))]
mod view;
/// Application projections, pending intents and native event reduction.
#[cfg(any(target_arch = "wasm32", test))]
mod view_model;
#[cfg(any(target_arch = "wasm32", test))]
mod workspace_fps;
/// Input translation for interactive workspace surfaces.
#[cfg(any(target_arch = "wasm32", test))]
mod workspace_input;

/// Consume the optional Studio bootstrap record once and surface invalid or duplicate data before
/// startup.
#[cfg(target_arch = "wasm32")]
fn load_studio_values() {
    let document = web_sys::window()
        .and_then(|w| w.document())
        .unwrap_or_else(|| wasm_bindgen::throw_str("Studio document unavailable"));
    let load = || -> Result<(), String> {
        let selector = "meta[name=mmltk-studio]";
        let meta = || {
            document
                .query_selector(selector)
                .map_err(|_| "Cannot inspect Studio bootstrap data")
        };
        let Some(element) = meta()? else {
            return Ok(());
        };
        let encoded = element
            .get_attribute("content")
            .ok_or("Missing Studio bootstrap data")?;
        element.remove();
        if meta()?.is_some() {
            return Err("Duplicate Studio bootstrap data".into());
        }
        studio::preview::install(&encoded).map_err(str::to_owned)
    };
    if let Err(reason) = load() {
        let message = format!("{reason}. Correct the local site and relaunch the GUI.");
        if let Some(detail) = document.get_element_by_id("mmltk-recovery-detail") {
            detail.set_text_content(Some(&message));
        }
        if let Some(panel) = document.get_element_by_id("mmltk-recovery") {
            let _ = panel.remove_attribute("hidden");
        }
        wasm_bindgen::throw_str(&message);
    }
}

/// Launch Iced with the Studio and Fluent fonts, application subscriptions and WebGPU backend.
#[cfg(any(target_arch = "wasm32", test))]
pub fn run() -> iced::Result {
    use iced::Backend;
    use iced::backend::Api;

    #[cfg(target_arch = "wasm32")]
    load_studio_values();
    let mut fonts = iced_fluent_theme::font::load();
    fonts.extend(studio::FONT_ASSETS.map(std::borrow::Cow::Borrowed));
    let settings = iced::Settings {
        fonts,
        default_font: iced_fluent_theme::font::REGULAR,
        default_text_size: 14.0.into(),
        ..iced::Settings::default()
    };
    iced::application(app::boot, app::update, app::view)
        .settings(settings)
        .title("mmltk")
        .subscription(app::subscription)
        .theme(app::theme)
        .scale_factor(app::scale_factor)
        .backend(Backend::Hardware(Api::WebGPU))
        .run()
}
