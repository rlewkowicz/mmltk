use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::studio::explore_source::{self as site, Action};
use crate::view::image_viewer::{UpscaleIds, UpscaleOptions};
use crate::view_model::ApplicationModel;

/// Stable control identities for the three detail enlargement choices.
const UPSCALE: UpscaleIds = UpscaleIds {
    basic: super::DETAIL_UPSCALE_BASIC_ID,
    fast: super::DETAIL_UPSCALE_FAST_ID,
    neural: super::DETAIL_UPSCALE_NEURAL_ID,
};

/// Action originating in the selected sample viewer.
#[derive(Debug, Clone)]
pub enum Message {
    /// Move to the previous sample in the current order.
    PreviousRequested,
    /// Move to the next sample in the current order.
    NextRequested,
    /// Dismiss the viewer to resume gallery browsing.
    CloseRequested,
    /// Transfer the viewed sample to annotation.
    OpenAnnotationRequested,
    /// Choose an enlargement method for this image.
    UpscaleRequested(
        /// Kernel to apply to the displayed detail.
        crate::generated::UpscaleKernel,
    ),
    /// Change the dimensions used to present the sample.
    DetailSourceSelected(
        /// Use original dimensions when enabled.
        bool,
    ),
    /// Restore fitted placement of the displayed image.
    FitRequested,
    /// Change which annotation layers appear over the sample.
    Overlay(
        /// Shared overlay toggle scoped to the viewer.
        super::overlay::Message,
    ),
}

/// Application work requested by detail interactions.
#[derive(Debug, Clone)]
pub(super) enum Outcome {
    /// Forward backward navigation to the application.
    PreviousRequested,
    /// Forward advance to the following matching image.
    NextRequested,
    /// Request removal of the current detail selection.
    CloseRequested,
    /// Request annotation import from this viewer.
    OpenAnnotationRequested,
    /// Submit enlargement for the current source.
    UpscaleRequested(
        /// Selected kernel retained across application dispatch.
        crate::generated::UpscaleKernel,
    ),
    /// Submit a changed original-dimensions preference.
    DetailUpdated(
        /// Native viewer update corresponding to the local selection.
        crate::generated::ExploreDetailUpdate,
    ),
    /// Refresh visible labels or geometry on the current image.
    OverlayUpdated(
        /// Overlay state composed with previously presented choices.
        crate::generated::ExploreOverlay,
    ),
}

/// Handle fit locally and forward navigation or validated display changes.
pub(super) fn update(
    state: &mut super::state::State,
    model: &crate::view_model::ExploreModel,
    message: Message,
) -> Result<Option<Outcome>, String> {
    Ok(Some(match message {
        Message::PreviousRequested => Outcome::PreviousRequested,
        Message::NextRequested => Outcome::NextRequested,
        Message::CloseRequested => Outcome::CloseRequested,
        Message::OpenAnnotationRequested => Outcome::OpenAnnotationRequested,
        Message::UpscaleRequested(kernel) => Outcome::UpscaleRequested(kernel),
        Message::DetailSourceSelected(showoriginaldimensions) => {
            state.choose_detail_original(showoriginaldimensions);
            Outcome::DetailUpdated(crate::generated::ExploreDetailUpdate {
                showoriginaldimensions,
            })
        }
        Message::FitRequested => {
            state.fit_revision = state.fit_revision.wrapping_add(1);
            return Ok(None);
        }
        Message::Overlay(message) => Outcome::OverlayUpdated(super::overlay::update(
            state,
            model.snapshot.as_ref(),
            message,
        )?),
    }))
}

/// Viewer controls for source dimensions and viewport placement.
pub(crate) struct ExploreSource {
    /// Show the inspected image at its original dimensions.
    pub(crate) original: bool,
    /// Allow source changes after settings settle.
    pub(crate) enabled: bool,
    /// Keep local fitting available independently of source changes.
    pub(crate) fit: bool,
}

impl crate::studio::Page for ExploreSource {
    /// Assign detail source controls to the Explore workflow.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Explore;
}

/// Render a validated detail image with overlays, scaling and admitted navigation.
pub(super) fn view<'a>(
    state: &'a super::state::State,
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
    surface: Surface,
    content: crate::presentation_surface::DetailContent,
    input: crate::workspace_input::Binding,
) -> Element<'a, Message> {
    let available = !settings.has_local_edits() && model.explore_mutation_available();
    let original = state.detail_original(&content);
    let selected = content
        .viewer_identity()
        .expect("validated detail viewer")
        .1;
    let overlay = state
        .presented_filter(model.explore.snapshot.as_ref())
        .map_or(content.overlay(), |request| request.overlay);
    let image = crate::view::image_viewer::image(
        content.configure_surface(surface, original, state.fit_revision),
        crate::presentation_surface::labels::Source::Detail(content.clone(), overlay.showlabels),
        Some(input.for_source(content.frame().source.kind, 0, None)),
        crate::workspace_fps::enabled(settings),
        super::DETAIL_WORKSPACE_ID,
        model
            .explore
            .snapshot
            .as_ref()
            .is_some_and(|s| s.busy || s.renderpending)
            || model.viewer_upscale_busy(),
    );
    let picker = UpscaleOptions::new(
        UPSCALE,
        model.displayed_upscale_kernel(),
        model
            .requested_upscale
            .as_ref()
            .map(|request| request.kernel),
        model.upscale_start_available(),
        model
            .upscale_snapshot
            .as_ref()
            .and_then(|snapshot| snapshot.pending.as_ref())
            .map(|request| request.kernel),
    );
    let controls = ExploreSource {
        original,
        enabled: available,
        fit: true,
    };
    let source = site::view(
        &site::State::default(),
        &controls,
        super::overlay::view(overlay, available, true),
    )
    .map(|action| match action {
        Action::SourceFit => Message::FitRequested,
        Action::SourceOriginal(value) => Message::DetailSourceSelected(value),
        Action::SourceOverlay(value) => Message::Overlay(value),
    });
    crate::view::image_viewer::panel(
        selected,
        image,
        source,
        crate::view::image_viewer::PanelIds {
            image: super::DETAIL_WORKSPACE_ID,
            previous: super::DETAIL_PREVIOUS_ID,
            next: super::DETAIL_NEXT_ID,
            close: super::DETAIL_CLOSE_ID,
            annotate: super::DETAIL_ANNOTATE_ID,
        },
        available.then_some(Message::PreviousRequested),
        available.then_some(Message::NextRequested),
        available.then_some(Message::CloseRequested),
        (model.annotation_import_available() && !settings.has_local_edits())
            .then_some(Message::OpenAnnotationRequested),
        picker,
        Message::UpscaleRequested,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn detail_source_and_upscale_actions_remain_distinct() {
        let mut state = super::super::state::State::default();
        let model = crate::view_model::ExploreModel {
            snapshot: Some(crate::view_model::test_support::explore_snapshot()),
            ..Default::default()
        };
        assert!(matches!(
            update(&mut state, &model, Message::DetailSourceSelected(true)).unwrap(),
            Some(Outcome::DetailUpdated(
                crate::generated::ExploreDetailUpdate {
                    showoriginaldimensions: true
                }
            ))
        ));
        let detail = crate::generated::encode_explore_UpdateDetail(
            11,
            crate::generated::ExploreDetailUpdate {
                showoriginaldimensions: true,
            },
        );
        assert_eq!(
            detail.endpoint,
            crate::generated::ApplicationIntentEndpoint::ExploreUpdateDetail
        );
        assert_eq!(detail.record.fields.len(), 1);
        assert!(
            update(&mut state, &model, Message::FitRequested)
                .unwrap()
                .is_none()
        );
        assert_eq!(state.fit_revision, 1);
        for kernel in crate::generated::UPSCALE_KERNEL_VALUES.iter().copied() {
            assert!(matches!(
                update(&mut state, &model, Message::UpscaleRequested(kernel)).unwrap(),
                Some(Outcome::UpscaleRequested(actual)) if actual == kernel
            ));
        }
        use crate::generated::UpscaleKernel::{Default as Basic, RealPlksr, ShiftLut};
        let picker = UpscaleOptions::new(UPSCALE, Some(Basic), Some(Basic), false, Some(ShiftLut));
        assert!(!picker.enabled);
        assert_eq!(
            picker
                .iter()
                .map(|choice| (
                    choice.kernel,
                    choice.id,
                    choice.label,
                    choice.active,
                    choice.pending
                ))
                .collect::<Vec<_>>(),
            [
                (Basic, "explore.detail.upscale.basic", "Basic", true, false),
                (ShiftLut, "explore.detail.upscale.fast", "Fast", false, true),
                (
                    RealPlksr,
                    "explore.detail.upscale.neural",
                    "Neural",
                    false,
                    false
                ),
            ]
        );
        for choice in
            UpscaleOptions::new(UPSCALE, Some(ShiftLut), Some(Basic), true, Some(RealPlksr)).iter()
        {
            assert_eq!(choice.pending, choice.kernel == Basic);
        }
    }

    #[test]
    fn independent_overlay_edits_merge_before_native_admission() {
        let mut state = super::super::state::State::default();
        let mut snapshot = crate::view_model::test_support::explore_snapshot();
        snapshot.ready = true;
        let model = crate::view_model::ExploreModel {
            snapshot: Some(snapshot),
            ..Default::default()
        };
        update(
            &mut state,
            &model,
            Message::Overlay(super::super::overlay::Message::OverlayBoxes(false)),
        )
        .unwrap();
        update(
            &mut state,
            &model,
            Message::Overlay(super::super::overlay::Message::OverlayMasks(false)),
        )
        .unwrap();
        let Some(Outcome::OverlayUpdated(overlay)) = update(
            &mut state,
            &model,
            Message::Overlay(super::super::overlay::Message::OverlayLabels(true)),
        )
        .unwrap() else {
            panic!("typed semantic outcome");
        };
        assert!(!overlay.showboxes && !overlay.showmasks && overlay.showlabels);
    }
}
