//! Requests consume one native payload and bind it to one operation.
//!
//! ```compile_fail,E0308
//! use mmltk_browser_app::generated::{request, SettingsResetRequest};
//! let _ = request::DatasetCompile(SettingsResetRequest {});
//! ```
//!
//! ```compile_fail,E0308
//! use mmltk_browser_app::generated::{request, Train};
//! fn start(_: request::TrainingStart) {}
//! start(request::DatasetCompile(Train {}));
//! ```
//!
//! ```compile_fail,E0382
//! use mmltk_browser_app::generated::request::{Intent, DatasetStop};
//! let stop = DatasetStop;
//! let first = stop.encode(1);
//! let second = stop.encode(2);
//! ```
//!
//! ```compile_fail,E0277
//! use mmltk_browser_app::generated::*;
//! struct WrongEncoder;
//! impl request::Intent for WrongEncoder {
//!     const ENDPOINT: ApplicationIntentEndpoint = ApplicationIntentEndpoint::DatasetStop;
//!     fn encode(self, id: u64) -> EncodedApplicationIntent { encode_validation_Stop(id) }
//! }
//! ```
//!
//! Each projection must handle every case for its owner.
//!
//! ```compile_fail,E0004
//! use mmltk_browser_app::generated::DatasetApplicationReply;
//! fn project(reply: DatasetApplicationReply) {
//!     match reply { DatasetApplicationReply::Compile(_) => {} }
//! }
//! ```
//!
//! ```compile_fail,E0004
//! use mmltk_browser_app::generated::DatasetApplicationEvent;
//! fn project(event: DatasetApplicationEvent) {
//!     match event { DatasetApplicationEvent::DatasetChanged(_) => {} }
//! }
//! ```
//!
//! Only owners whose every intent returns their snapshot have a consuming conversion.
//!
//! ```compile_fail,E0599
//! use mmltk_browser_app::generated::TrainingApplicationReply;
//! fn snapshot(reply: TrainingApplicationReply) { let _ = reply.into_snapshot(); }
//! ```
//!
//! Drafts bind fields by owner. Only writable leaves admit edits, and
//! structured recipe changes go through their native transaction.
//!
//! ```compile_fail,E0277
//! use mmltk_browser_app::generated::settings_access::*;
//! fn bind(draft: &ValidateDraft<'_>) {
//!     let _ = draft.bind(field_workflows::field_train::field_request::field_epochs::FIELD);
//! }
//! ```
//!
//! ```compile_fail,E0599
//! use mmltk_browser_app::generated::settings_access::*;
//! fn change(draft: &TrainDraft<'_>) {
//!     let _ = draft.bind(field_workflows::field_train::field_request::field_output_dir::FIELD).edit(String::new());
//! }
//! ```
//!
//! ```compile_fail,E0599
//! use mmltk_browser_app::generated::settings_access::*;
//! fn change(draft: &TrainDraft<'_>) {
//!     let _ = draft.bind(field_workflows::field_train::field_request::field_recipe::field_lr::FIELD).edit(0.1);
//! }
//! ```
//!
//! ```compile_fail,E0308
//! use mmltk_browser_app::generated::settings_access::*;
//! fn change(draft: &TrainDraft<'_>) {
//!     let _ = draft.bind(field_workflows::field_train::field_request::field_epochs::FIELD).edit(4.5);
//! }
//! ```

#![allow(dead_code)]

/// Bind generated settings descriptors to workflow-scoped drafts and edits.
mod settings_binding;
pub use settings_binding::SettingsChange;

include!(env!("MMLTK_APPLICATION_BINDINGS_PATH"));

#[cfg(test)]
#[test]
fn reflected_enums_supply_stable_keys_for_retained_components() {
    fn key<T: Copy + Eq + std::hash::Hash>() {}
    key::<FeatureId>();
    key::<ModelTask>();
}
