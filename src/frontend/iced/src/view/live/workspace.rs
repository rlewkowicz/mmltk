use super::Message;
use crate::generated::{FeatureId, LiveViewState};
use crate::studio::live_workspace::Action;
use crate::view::workflow::overlay_controls::{Message as Overlay, OverlayOptions};

use crate::view::shared::image_assist::Scale;

pub(crate) struct LiveWorkspace {
    pub(crate) overlay: OverlayOptions,
    pub(crate) neon: bool,
    pub(crate) opacity: Option<Scale>,
    pub(crate) fit: bool,
    pub(crate) skeletons: bool,
    pub(crate) uncertainty: bool,
    pub(crate) height: f32,
    pub(crate) image_height: f32,
}

impl crate::studio::Page for LiveWorkspace {
    const FEATURE: FeatureId = FeatureId::Live;
}

impl LiveWorkspace {
    pub(super) fn project(
        draft: Option<&LiveViewState>,
        editable: bool,
        picker: bool,
        surface: Option<crate::presentation_surface::Surface>,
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
            image_height: crate::view::workspace::display_height(
                crate::view::workflow::PaneLayout::new(width).center,
                surface,
            ),
            skeletons,
            uncertainty: display.is_some_and(|d| d.uncertainty),
            height: (primary * 4.0 + 10.0).max(66.0),
        }
    }

    pub(super) fn message(action: Action) -> Message {
        match action {
            Action::ViewerForward(message) => message,
            Action::ViewerFit => Message::FitRequested,
            Action::ViewerNeon(enabled) => Message::NeonMasks(enabled),
            Action::ActionsInteger(_target, value) => Message::MaskOpacity(value as f32 / 100.0),
            Action::ActionsChange(_target, value) => Message::MaskOpacity(value / 100.0),
            Action::ActionsFinish => Message::MaskOpacityFinished,
            Action::ViewerUncertainty(enabled) => Message::Uncertainty(enabled),
            Action::OverlayLabels(enabled) => Message::Overlay(Overlay::OverlayLabels(enabled)),
            Action::OverlayBoxes(enabled) => Message::Overlay(Overlay::OverlayBoxes(enabled)),
            Action::OverlayMasks(enabled) => Message::Overlay(Overlay::OverlayMasks(enabled)),
            Action::OverlayKeypoints(enabled) => {
                Message::Overlay(Overlay::OverlayKeypoints(enabled))
            }
        }
    }
}
