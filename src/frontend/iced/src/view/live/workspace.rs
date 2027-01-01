use super::Message;
use crate::generated::{FeatureId, LiveViewState};
use crate::studio::live_workspace::Action;
use crate::view::workflow::overlay_controls::OverlayOptions;

use crate::view::shared::image_assist::Scale;

/// Provides Live image controls and responsive viewer dimensions.
pub(crate) struct LiveWorkspace {
    /// Display toggles derived from the draft and gated by editability.
    pub(crate) overlay: OverlayOptions,
    /// Whether masks use the neon presentation.
    pub(crate) neon: bool,
    /// Mask opacity control in percent with one percentage point steps.
    pub(crate) opacity: Option<Scale>,
    /// Whether a display surface is available outside the picker.
    pub(crate) fit: bool,
    /// Whether the last-frame review toggle is offered.
    pub(crate) review: bool,
    /// Whether the viewer currently shows the retained frame.
    pub(crate) reviewing: bool,
    /// Whether model or preset support warrants skeleton controls.
    pub(crate) skeletons: bool,
    /// Whether to display uncertainty on the image.
    pub(crate) uncertainty: bool,
    /// Logical pixels allocated for controls, with extra space for the picker.
    pub(crate) height: f32,
    /// Image display height in logical pixels derived from the center pane and surface.
    pub(crate) image_height: f32,
}

impl crate::studio::Page for LiveWorkspace {
    /// Scope viewer interactions to the Live feature.
    const FEATURE: FeatureId = FeatureId::Live;
}

impl LiveWorkspace {
    /// Compute display options and viewer sizing from draft, surface and model capabilities.
    pub(super) fn project(
        draft: Option<&LiveViewState>,
        editable: bool,
        picker: bool,
        surface: Option<crate::presentation_surface::Surface>,
        review: Option<bool>,
        width: f32,
        skeletons: bool,
        primary: f32,
    ) -> Self {
        let display = draft.map(|s| &s.display);
        Self {
            overlay: OverlayOptions {
                prefix: "live",
                labels: display.is_some_and(|d| d.labels),
                masks: display.is_some_and(|d| d.masks),
                boxes: display.is_some_and(|d| d.boxes),
                keypoints: display.is_some_and(|d| d.skeletons),
                labels_enabled: editable,
                editable,
            },
            neon: display.is_some_and(|d| d.neonmasks),
            opacity: display.map(|display| {
                let range = crate::view::shared::image_assist::bounds(
                    crate::generated::constraint_workflowslivedisplaymaskopacity(),
                );
                Scale::new(
                    None,
                    display.maskopacity * 100.0,
                    range.start() * 100.0..=range.end() * 100.0,
                    1.0,
                )
            }),
            fit: !picker && surface.is_some(),
            review: review.is_some(),
            reviewing: review == Some(true),
            image_height: crate::view::workspace::display_height(
                crate::view::workflow::PaneLayout::new(width).center,
                surface,
            ),
            skeletons,
            uncertainty: display.is_some_and(|d| d.uncertainty),
            height: if picker {
                (primary * 5.0 + 20.0).max(90.0)
            } else {
                (primary * 4.0 + 10.0).max(66.0)
            },
        }
    }

    /// Translate viewer actions to Live messages, converting opacity percentages back to fractions.
    pub(super) fn message(action: Action) -> Message {
        match action {
            Action::ViewerForward(message) => message,
            Action::ViewerFit => Message::FitRequested,
            Action::ViewerReview => Message::ToggleLastFrame,
            Action::ViewerNeon(enabled) => Message::NeonMasks(enabled),
            Action::ActionsInteger(_target, value) => Message::MaskOpacity(value as f32 / 100.0),
            Action::ActionsChange(_target, value) => Message::MaskOpacity(value / 100.0),
            Action::ActionsFinish => Message::MaskOpacityFinished,
            Action::ViewerUncertainty(enabled) => Message::Uncertainty(enabled),
            Action::OverlayLabels(value) => {
                Message::Overlay(crate::generated::edit_workflowslivedisplaylabels, value)
            }
            Action::OverlayBoxes(value) => {
                Message::Overlay(crate::generated::edit_workflowslivedisplayboxes, value)
            }
            Action::OverlayMasks(value) => {
                Message::Overlay(crate::generated::edit_workflowslivedisplaymasks, value)
            }
            Action::OverlayKeypoints(value) => {
                Message::Overlay(crate::generated::edit_workflowslivedisplayskeletons, value)
            }
        }
    }
}
