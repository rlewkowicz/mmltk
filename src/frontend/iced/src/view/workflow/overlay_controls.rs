//! Overlay visibility is rendered from the presented state. Each page owns
//! the distinction between local labels and native overlay decisions.
use crate::fluent_theme::Element;
use crate::studio::overlay_controls;

/// Reuses typed Studio visibility actions for page-specific overlay handling.
pub(crate) use overlay_controls::Action as Message;

/// Reports displayed layers and which visibility options the owner can change.
pub(crate) struct OverlayOptions {
    /// Control identity prefix distinguishing overlay groups.
    pub(crate) prefix: &'static str,
    /// Whether class labels are currently selected.
    pub(crate) labels: bool,
    /// Whether segmentation masks are currently selected.
    pub(crate) masks: bool,
    /// Whether bounding boxes are currently selected.
    pub(crate) boxes: bool,
    /// Whether keypoint skeletons are currently selected.
    pub(crate) keypoints: bool,
    /// Whether the label toggle is enabled independently of native layers.
    pub(crate) labels_enabled: bool,
    /// Whether the owner accepts overlay changes.
    pub(crate) editable: bool,
}

impl crate::studio::Global for OverlayOptions {}

impl OverlayOptions {
    /// Render unwrapped visibility controls for base layers and skeletons.
    pub(crate) fn view(&self) -> Element<'static, Message> {
        overlay_controls::view(&overlay_controls::State::default(), self, false, true, true)
    }
}
