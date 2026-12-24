//! Overlay visibility is rendered from the presented state. Each page owns
//! the distinction between local labels and native overlay decisions.
use crate::fluent_theme::Element;
use crate::studio::overlay_controls;

pub(crate) use overlay_controls::Action as Message;

pub(crate) struct OverlayOptions {
    pub(crate) prefix: &'static str,
    pub(crate) labels: bool,
    pub(crate) masks: bool,
    pub(crate) boxes: bool,
    pub(crate) keypoints: bool,
    pub(crate) labels_enabled: bool,
    pub(crate) editable: bool,
}

impl crate::studio::Global for OverlayOptions {}

impl OverlayOptions {
    pub(crate) fn view(&self) -> Element<'static, Message> {
        overlay_controls::view(&overlay_controls::State::default(), self, false, true, true)
    }
}
