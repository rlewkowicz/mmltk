//! Inspector-only fixture time and bounded observation of the real command path.
//! Neither an effect receipt nor this clock is used for native admission.
use std::cell::Cell;
use std::time::Duration;

mod fixture;

thread_local! {
    //// Optional fixed observation time local to the current inspector thread.
    static SAMPLE: Cell<Option<Duration>> = const { Cell::new(None) };
}

/// Read the configured Studio capture duration, if enabled.
pub(crate) fn elapsed() -> Option<Duration> {
    SAMPLE.get()
}

#[cfg(target_arch = "wasm32")]
pub(crate) use browser::{attach, configure, install, observe};

/// Browser bindings for deterministic Studio inspection and bounded effect capture.
#[cfg(target_arch = "wasm32")]
mod browser {
    use super::{Duration, SAMPLE, elapsed};
    use std::cell::RefCell;
    use wasm_bindgen::JsValue;

    /// Ordered diagnostic history of observed application effects.
    #[derive(Default)]
    struct Trace {
        /// Retained entries from the first 4,096 observed effects.
        entries: Vec<String>,
        /// Whether later effects were omitted from the capture.
        truncated: bool,
    }

    thread_local! {
        //// Thread-local storage for the active parity observation history.
        static TRACE: RefCell<Trace> = RefCell::default();
        //// Optional scene selected for installation after a clean bootstrap.
        static FIXTURE: std::cell::Cell<Option<super::fixture::Scene>> = const { std::cell::Cell::new(None) };
    }

    /// Read the observation time up to 60 seconds and configure the caret clock and optional
    /// fixture.
    pub(crate) fn configure() {
        let params = web_sys::window()
            .and_then(|window| window.location().search().ok())
            .and_then(|search| web_sys::UrlSearchParams::new_with_str(&search).ok());
        let milliseconds = params
            .as_ref()
            .and_then(|params| params.get("mmltk_studio_elapsed_ms"))
            .and_then(|value| value.parse::<u64>().ok())
            .filter(|&value| value <= 60_000);
        SAMPLE.set(milliseconds.map(Duration::from_millis));
        iced::widget::caret::set_capture_time(elapsed());
        FIXTURE.set(
            milliseconds
                .and(params)
                .and_then(|params| params.get("mmltk_studio_fixture"))
                .and_then(|value| super::fixture::Scene::parse(&value)),
        );
    }

    /// Apply the selected scene to a clean model and record its installation.
    pub(crate) fn install(model: &mut crate::view_model::ApplicationModel) {
        if let Some(scene) = FIXTURE.get() {
            scene
                .install(model)
                .expect("inspector fixture requires a clean bootstrap");
            observe(|| format!("fixture:{scene:?}"));
        }
    }

    /// Lazily format an effect only during timed capture and while space remains.
    pub(crate) fn observe(entry: impl FnOnce() -> String) {
        if elapsed().is_some() {
            TRACE.with_borrow_mut(|trace| {
                if trace.entries.len() < 4096 {
                    trace.entries.push(entry());
                } else {
                    trace.truncated = true;
                }
            });
        }
    }

    /// Attach timing, application state and bounded effect observations to inspected products.
    pub(crate) fn attach(products: &js_sys::Object, model: &crate::view_model::ApplicationModel) {
        let Some(sample) = elapsed() else { return };
        let state = js_sys::Object::new();
        let set = |name: &str, value: JsValue| {
            let _ = js_sys::Reflect::set(&state, &name.into(), &value);
        };
        set("elapsedMs", (sample.as_millis() as u32).into());
        set("connection", model.connection.label().into());
        set("pending", (model.pending_count() as u32).into());
        set("catalogRows", (model.live_catalog_rows.len() as u32).into());
        if let Some(settings) = &model.settings_snapshot {
            set("settingsRevision", settings.revision.to_string().into());
        }
        if let Some(dialog) = &model.file_dialog {
            set("dialogGeneration", dialog.generation.to_string().into());
            set("dialogActive", dialog.active.into());
        }
        if let Some(selection) = &model.model_snapshot {
            set("modelGeneration", selection.generation.to_string().into());
            set("modelActive", selection.active.into());
        }
        TRACE.with_borrow(|trace| {
            let effects = js_sys::Array::new();
            for effect in &trace.entries {
                effects.push(&effect.as_str().into());
            }
            set("effects", effects.into());
            set("truncated", trace.truncated.into());
        });
        let _ = js_sys::Reflect::set(products, &"studio".into(), &state);
    }
}

#[cfg(test)]
pub(crate) fn at_sample<T>(sample: Duration, check: impl FnOnce() -> T) -> T {
    struct Restore(Option<Duration>);
    impl Drop for Restore {
        fn drop(&mut self) {
            SAMPLE.set(self.0);
        }
    }
    let _restore = Restore(SAMPLE.replace(Some(sample)));
    check()
}
