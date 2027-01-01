use super::notices::{Origin, failure, warning};
use crate::generated::{
    ExploreApplicationEvent, ExploreApplicationReply, UpscaleApplicationEvent,
    UpscaleApplicationReply,
};
use crate::generated::{ExploreClassSelection, ExploreClassSelectionMode, ExploreViewState};

impl ExploreViewState {
    /// Return the inclusive column limits required by the generated Explore grid constraint.
    pub(crate) const fn gallery_column_range() -> std::ops::RangeInclusive<i32> {
        let bounds = crate::generated::constraint_workflowsexploregridwidth();
        let minimum = bounds.minimum.expect("Explore column minimum") as i32;
        let maximum = bounds.maximum.expect("Explore column maximum") as i32;
        minimum..=maximum
    }

    /// Clamp the configured gallery width to the permitted number of columns.
    pub(crate) fn gallery_columns(&self) -> u32 {
        let range = Self::gallery_column_range();
        self.gridwidth.clamp(*range.start(), *range.end()) as u32
    }
}

impl ExploreClassSelection {
    /// Counts the normalized selection in a committed native catalog.
    pub(crate) fn selected_count(&self, catalog_count: usize) -> usize {
        match self.mode {
            ExploreClassSelectionMode::All => catalog_count,
            ExploreClassSelectionMode::None => 0,
            ExploreClassSelectionMode::Subset => self.classes.len(),
        }
    }

    /// Expand the selected class mode to catalog flags, ignoring out-of-range subset indices.
    pub(crate) fn membership(&self, catalog_count: usize) -> Vec<bool> {
        let mut membership = vec![self.mode == ExploreClassSelectionMode::All; catalog_count];
        if self.mode == ExploreClassSelectionMode::Subset {
            for &category in &self.classes {
                if let Some(selected) = membership.get_mut(category as usize) {
                    *selected = true;
                }
            }
        }
        membership
    }
}

/// Pairs committed dataset state with requested navigation and pending view edits.
#[derive(Debug, Clone, Default)]
pub struct ExploreModel {
    /// Holds the accepted Explore projection including any ongoing export.
    pub snapshot: Option<crate::generated::ExploreSnapshot>,
    /// Stages the next overlay appearance for dispatch.
    pub desired_overlay: Option<crate::generated::ExploreOverlay>,
    /// Retains the requested class and sample filter update.
    pub desired_filter: Option<crate::generated::ExploreFilterUpdate>,
    /// Holds changes to preview augmentation awaiting dispatch.
    pub desired_augmentation: Option<crate::generated::ExploreAugmentationUpdate>,
    /// Carries requested detail view parameters.
    pub desired_detail: Option<crate::generated::ExploreDetailUpdate>,
    /// Identifies the selection the viewer wants to reach.
    pub desired_selection: Option<u32>,
    /// Tracks the selection already requested from the native owner.
    pub requested_selection: Option<u32>,
    /// Accumulates signed navigation steps before resolving a new selection.
    pub navigation_offset: i64,
    /// Marks a dataset open operation awaiting submission.
    pub desired_open: bool,
    /// Requests closure of the current Explore dataset.
    pub desired_close: bool,
    /// Requests a new sampling order for the dataset.
    pub desired_reroll: bool,
    /// Requests fresh augmentation randomness for preview.
    pub desired_augmentation_reroll: bool,
}

/// Summarizes dataset readiness for the visible Explore panel.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ExplorePresentationState {
    /// Indicates a busy operation without reported failure.
    Loading,
    /// Covers absent data and datasets with no matching samples.
    Empty,
    /// Displays a failure when there is no populated result to show.
    Error,
    /// Keeps a ready result with matching samples available for display.
    Populated,
}

impl ExploreModel {
    /// Count installed class names or return zero without a dataset.
    pub(crate) fn class_count(&self) -> usize {
        self.snapshot
            .as_ref()
            .map_or(0, |snapshot| snapshot.dataset.classnames.len())
    }

    /// Return ready and total tile counts for a ready gallery with a nonzero generation and one
    /// slot per visible image.
    pub fn gallery_progress(&self) -> Option<(usize, usize)> {
        let snapshot = self.snapshot.as_ref()?;
        if !snapshot.ready
            || snapshot.mode != crate::generated::ExploreMode::Gallery
            || snapshot.gallery.generation == 0
            || snapshot.gallery.slots.len() != snapshot.order.visibleindices.len()
        {
            return None;
        }
        Some((
            snapshot
                .gallery
                .slots
                .iter()
                .filter(|ready| **ready)
                .count(),
            snapshot.order.visibleindices.len(),
        ))
    }

    /// Choose a loading, populated, error or empty panel from the accepted snapshot.
    pub fn presentation_state(&self) -> ExplorePresentationState {
        match self.snapshot.as_ref() {
            Some(snapshot) if snapshot.busy && snapshot.failure.is_empty() => {
                ExplorePresentationState::Loading
            }
            Some(snapshot) if snapshot.ready && snapshot.order.matchingcount != 0 => {
                ExplorePresentationState::Populated
            }
            Some(snapshot) if !snapshot.failure.is_empty() => ExplorePresentationState::Error,
            Some(_) | None => ExplorePresentationState::Empty,
        }
    }

    /// Describe cancellation, failure, dataset readiness or tile preparation for the current panel.
    pub fn presentation_title(&self) -> &'static str {
        match self.presentation_state() {
            _ if self
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.cancellationrequested) =>
            {
                "Closing dataset"
            }
            ExplorePresentationState::Loading => "Opening compiled dataset",
            ExplorePresentationState::Empty
                if self
                    .snapshot
                    .as_ref()
                    .is_some_and(|snapshot| snapshot.ready) =>
            {
                "No samples match the filters"
            }
            ExplorePresentationState::Empty => "Waiting for a dataset",
            ExplorePresentationState::Error => "Waiting for a dataset",
            ExplorePresentationState::Populated
                if self
                    .gallery_progress()
                    .is_some_and(|(ready, total)| ready < total) =>
            {
                "Preparing visible tiles"
            }
            ExplorePresentationState::Populated => "Dataset ready",
        }
    }

    /// Account for drawable availability and gallery restoration while preserving cancellation and
    /// failure messages.
    pub fn gallery_title(
        &self,
        drawable: bool,
        presentation: super::GalleryPresentation,
    ) -> &'static str {
        if self
            .snapshot
            .as_ref()
            .is_some_and(|snapshot| snapshot.cancellationrequested)
        {
            return self.presentation_title();
        }
        if self
            .snapshot
            .as_ref()
            .is_some_and(|snapshot| !snapshot.failure.is_empty())
        {
            return self.presentation_title();
        }
        if !drawable
            && self
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && snapshot.order.matchingcount != 0)
        {
            if matches!(presentation, super::GalleryPresentation::Unavailable) {
                return "Restoring gallery";
            }
            if self.snapshot.as_ref().is_some_and(|snapshot| snapshot.busy)
                || self
                    .gallery_progress()
                    .is_some_and(|(ready, total)| ready < total)
            {
                return "Preparing visible tiles";
            }
            return "Restoring gallery";
        }
        self.presentation_title()
    }

    /// Discard outstanding navigation and edits while retaining the installed dataset projection.
    pub fn reset_transport(&mut self) {
        let snapshot = self.snapshot.take();
        *self = Self {
            snapshot,
            ..Self::default()
        };
    }
}

use super::{
    ApplicationIntentEndpoint, ApplicationModel, Observation, PresentationSourceKind, UiError,
    UiErrorKind, merge_observation,
};

impl crate::generated::ExploreApplicationProjection<UiError> for ApplicationModel {
    /// Merge a full Explore projection and propagate consistency failures.
    fn project_explore_snapshot(
        &mut self,
        value: crate::generated::ExploreSnapshot,
    ) -> Result<(), UiError> {
        self.install_explore_snapshot(value).map(|_| ())
    }

    /// Merge export or dataset changes and report a failed preview as a warning when data survives.
    fn project_explore_event(&mut self, event: ExploreApplicationEvent) -> Result<(), UiError> {
        match event {
            ExploreApplicationEvent::ExploreExportChanged(value) => {
                self.install_explore_export(value.snapshot)?;
            }
            ExploreApplicationEvent::ExploreChanged(value) => {
                match self.install_explore_snapshot(value.snapshot)? {
                    Observation::Installed => {
                        if self.presentation_model.foreground()
                            == Some(PresentationSourceKind::Explore)
                        {
                            self.set_foreground_visual(Some(PresentationSourceKind::Explore));
                        }
                    }
                    Observation::Current | Observation::Stale => {}
                }
            }
            ExploreApplicationEvent::ExploreFailed(value) => {
                let retained_product = value.snapshot.ready;
                let owner = value.snapshot.dataset.identity;
                match self.install_explore_snapshot(value.snapshot)? {
                    Observation::Stale => {}
                    Observation::Installed | Observation::Current => {
                        self.notices.owned_condition(
                            super::notices::Origin::Explore,
                            owner,
                            true,
                            || {
                                if retained_product {
                                    super::notices::warning(
                                        "Explore preview unavailable",
                                        value.detail,
                                    )
                                } else {
                                    super::notices::failure(value.detail)
                                }
                            },
                        );
                    }
                }
            }
        }
        Ok(())
    }

    /// Validate filter reply ownership and merge the returned dataset or export state.
    fn project_explore_reply(
        &mut self,
        correlation: u64,
        reply: ExploreApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = match reply {
            ExploreApplicationReply::StartExport(state)
            | ExploreApplicationReply::CancelExport(state) => {
                self.install_explore_export(state)?;
                return Ok(());
            }
            ExploreApplicationReply::Snapshot(endpoint, snapshot) => {
                if endpoint == ApplicationIntentEndpoint::ExploreUpdateFilter
                    && self.pending_intent(correlation) != Some(endpoint)
                {
                    return Err(UiError::protocol(
                        "Explore filter reply did not match its pending endpoint",
                    ));
                }
                snapshot
            }
        };
        self.install_explore_snapshot(snapshot)?;
        Ok(())
    }
}

impl crate::generated::UpscaleApplicationProjection<UiError> for ApplicationModel {
    /// Install revision-checked upscale state without requiring a foreground change.
    fn project_upscale_snapshot(
        &mut self,
        value: crate::generated::UpscaleSnapshot,
    ) -> Result<(), UiError> {
        self.install_upscale_snapshot(value).map(|_| ())
    }

    /// Merge upscale changes and surface relevant failures with their native error category.
    fn project_upscale_event(&mut self, event: UpscaleApplicationEvent) -> Result<(), UiError> {
        match event {
            UpscaleApplicationEvent::UpscaleChanged(value) => {
                match self.install_upscale_snapshot(value.snapshot)? {
                    Observation::Installed => {
                        if self.current_upscale().is_some()
                            && matches!(
                                self.presentation_model.foreground(),
                                Some(
                                    PresentationSourceKind::Explore
                                        | PresentationSourceKind::Validation
                                        | PresentationSourceKind::Predict
                                        | PresentationSourceKind::Live
                                        | PresentationSourceKind::Upscale
                                )
                            )
                        {
                            self.set_foreground_visual(Some(PresentationSourceKind::Upscale));
                        }
                    }
                    Observation::Current | Observation::Stale => {}
                }
            }
            UpscaleApplicationEvent::UpscaleFailed(value) => {
                let generation = value.snapshot.revision;
                let current_failure = value.kind == crate::generated::UpscaleFailureKind::Physical
                    || value.request.is_none()
                    || value.request.as_ref() == self.requested_upscale.as_ref();
                match self.install_upscale_snapshot(value.snapshot)? {
                    Observation::Installed | Observation::Current => {
                        if self
                            .requested_upscale
                            .as_ref()
                            .is_some_and(|request| value.request.as_ref() == Some(request))
                        {
                            let source_kind = self.viewer_native_kind();
                            self.requested_upscale = None;
                            if self.presentation_model.foreground()
                                == Some(PresentationSourceKind::Upscale)
                            {
                                self.set_foreground_visual(Some(source_kind));
                            }
                        }
                        if value.request.as_ref() == self.sent_upscale.as_ref() {
                            self.sent_upscale = None;
                        }
                        if current_failure {
                            let (kind, title) = match value.kind {
                                crate::generated::UpscaleFailureKind::Unavailable => {
                                    (UiErrorKind::Unavailable, "Service unavailable")
                                }
                                crate::generated::UpscaleFailureKind::Failed
                                | crate::generated::UpscaleFailureKind::Physical => {
                                    (UiErrorKind::Failed, "Operation failed")
                                }
                            };
                            self.notices.terminal(
                                super::notices::Origin::Upscale,
                                0,
                                generation,
                                || {
                                    Some(UiError {
                                        kind,
                                        title,
                                        detail: value.detail,
                                    })
                                },
                            );
                        }
                    }
                    Observation::Stale => {}
                }
            }
        }
        Ok(())
    }

    /// Install the start result and select a current upscale, leaving stop completion to events.
    fn project_upscale_reply(
        &mut self,
        _correlation: u64,
        reply: UpscaleApplicationReply,
    ) -> Result<(), UiError> {
        match reply {
            UpscaleApplicationReply::Start(snapshot) => {
                let installed = self.install_upscale_snapshot(snapshot);
                if self.current_upscale().is_some() {
                    self.set_foreground_visual(Some(PresentationSourceKind::Upscale));
                }
                installed?;
            }
            UpscaleApplicationReply::Stop(()) => {}
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{ApplicationEvent, ApplicationReply};
    use crate::view_model::test_support::{bootstrapped, explore_snapshot, visual_frame};

    #[test]
    fn dense_membership_preserves_modes_duplicates_and_catalog_boundaries() {
        for count in [0, 1, 4] {
            for mode in [
                ExploreClassSelectionMode::All,
                ExploreClassSelectionMode::None,
                ExploreClassSelectionMode::Subset,
            ] {
                let selection = ExploreClassSelection {
                    mode,
                    classes: vec![3, u32::MAX, 1, 3, 0],
                };
                let actual = selection.membership(count);
                let expected: Vec<_> = (0..count)
                    .map(|index| match mode {
                        ExploreClassSelectionMode::All => true,
                        ExploreClassSelectionMode::None => false,
                        ExploreClassSelectionMode::Subset => {
                            selection.classes.contains(&(index as u32))
                        }
                    })
                    .collect();
                assert_eq!(actual, expected);
                assert_eq!(selection.membership(count), actual);
            }
        }
    }

    #[test]
    fn export_events_preserve_visual_state_and_survive_delayed_snapshots_and_replies() {
        use crate::generated::{ExploreExportChanged, ExploreExportStatus};
        crate::presentation_surface::reset_test_releases();
        let (mut model, publication) = crate::view_model::test_support::explore_presentation();
        let original = model.explore.snapshot.clone().unwrap();
        let physical = crate::view_model::test_support::current_explore_frame;
        let before_frame = crate::presentation_surface::metadata::product(publication).unwrap();
        let mut progress = original.datasetexport.clone();
        progress.revision += 2;
        progress.status = ExploreExportStatus::Running;
        progress.total = 400;
        progress.processed = 2;
        progress.written = 2;
        model.reduce_event(ApplicationEvent::ExploreExploreExportChanged(
            ExploreExportChanged {
                snapshot: progress.clone(),
            },
        ));
        let installed = model.explore.snapshot.as_ref().unwrap();
        assert_eq!(installed.revision, original.revision);
        assert_eq!(physical().as_ref(), Some(&before_frame));
        assert_eq!(installed.datasetexport, progress);

        model.install_explore_snapshot(original.clone()).unwrap();
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().datasetexport,
            progress
        );
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ExploreStartExport)
            .unwrap();
        let mut admitted = progress.clone();
        admitted.revision -= 1;
        admitted.processed = 0;
        admitted.written = 0;
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::ExploreStartExport(admitted)),
        );
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().datasetexport,
            progress
        );

        let mut browsed = original.clone();
        browsed.revision += 1;
        model.install_explore_snapshot(browsed).unwrap();
        progress.revision += 1;
        progress.status = ExploreExportStatus::Succeeded;
        let mut delayed = original;
        delayed.datasetexport = progress.clone();
        model.install_explore_snapshot(delayed).unwrap();
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().datasetexport,
            progress
        );
    }

    #[test]
    fn gallery_progress_counts_only_the_current_exact_visible_readiness() {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.order.visibleindices = vec![7, 2, 9];
        snapshot.gallery.generation = 8;
        snapshot.gallery.slots = vec![true, false, true];
        let mut model = ExploreModel {
            snapshot: Some(snapshot),
            ..ExploreModel::default()
        };
        assert_eq!(model.gallery_progress(), Some((2, 3)));
        model.snapshot.as_mut().unwrap().gallery.slots = vec![false; 3];
        assert_eq!(model.gallery_progress(), Some((0, 3)));
        model.snapshot.as_mut().unwrap().gallery.slots.clear();
        assert_eq!(model.gallery_progress(), None);
        model
            .snapshot
            .as_mut()
            .unwrap()
            .order
            .visibleindices
            .clear();
        assert_eq!(model.gallery_progress(), Some((0, 0)));
        model.snapshot.as_mut().unwrap().mode = crate::generated::ExploreMode::Detail;
        assert_eq!(model.gallery_progress(), None);
    }

    #[test]
    fn typed_snapshot_exhaustively_drives_explore_presentation_state() {
        let mut model = ExploreModel::default();
        assert_eq!(model.presentation_state(), ExplorePresentationState::Empty);

        let mut value = explore_snapshot();
        value.busy = true;
        model.snapshot = Some(value.clone());
        assert_eq!(
            model.presentation_state(),
            ExplorePresentationState::Loading
        );

        value.busy = false;
        value.failure = "open failed".into();
        model.snapshot = Some(value.clone());
        assert_eq!(model.presentation_state(), ExplorePresentationState::Error);

        value.failure.clear();
        value.ready = true;
        model.snapshot = Some(value.clone());
        assert_eq!(model.presentation_state(), ExplorePresentationState::Empty);

        value.order.matchingcount = 1;
        model.snapshot = Some(value.clone());
        assert_eq!(
            model.presentation_state(),
            ExplorePresentationState::Populated
        );
        value.failure = "replacement failed".into();
        model.snapshot = Some(value);
        assert_eq!(
            model.presentation_state(),
            ExplorePresentationState::Populated
        );
        assert_eq!(model.presentation_title(), "Dataset ready");
    }

    #[test]
    fn dataset_readiness_never_claims_an_absent_gallery_is_drawable() {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.order.matchingcount = 1;
        let mut model = ExploreModel {
            snapshot: Some(snapshot),
            ..Default::default()
        };
        for state in [
            super::super::GalleryPresentation::Inactive,
            super::super::GalleryPresentation::Restoring,
        ] {
            assert_eq!(model.gallery_title(false, state), "Restoring gallery");
            assert_eq!(model.gallery_title(true, state), "Dataset ready");
        }
        assert_eq!(
            model.gallery_title(false, super::super::GalleryPresentation::Unavailable),
            "Restoring gallery"
        );
        model.snapshot.as_mut().unwrap().busy = true;
        assert_eq!(
            model.gallery_title(false, super::super::GalleryPresentation::Inactive),
            "Preparing visible tiles"
        );
        model.snapshot.as_mut().unwrap().failure = "failed".into();
        for drawable in [false, true] {
            for busy in [false, true] {
                model.snapshot.as_mut().unwrap().busy = busy;
                for state in [
                    super::super::GalleryPresentation::Inactive,
                    super::super::GalleryPresentation::Unavailable,
                ] {
                    assert_eq!(
                        model.gallery_title(drawable, state),
                        model.presentation_title()
                    );
                    assert_eq!(model.gallery_title(drawable, state), "Dataset ready");
                }
            }
        }
    }

    #[test]
    fn failed_runtime_and_transport_keep_normal_empty_copy() {
        let mut snapshot = explore_snapshot();
        snapshot.failure = "Unavailable".into();
        snapshot.busy = true;
        snapshot.failurekind = crate::generated::ExploreFailureKind::RuntimeInitialization;
        let mut model = ExploreModel {
            snapshot: Some(snapshot),
            ..Default::default()
        };
        assert_eq!(model.presentation_title(), "Waiting for a dataset");
        model.snapshot.as_mut().unwrap().failurekind =
            crate::generated::ExploreFailureKind::SelectedTransportUnavailable;
        assert_eq!(model.presentation_title(), "Waiting for a dataset");
        assert_eq!(
            model.gallery_title(false, super::super::GalleryPresentation::Unavailable),
            model.presentation_title(),
        );
        assert_eq!(model.presentation_state(), ExplorePresentationState::Error);
    }

    #[test]
    fn recoverable_failure_keeps_the_retained_gallery_visible() {
        let mut model = bootstrapped();
        let mut snapshot = model.explore.snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.ready = true;
        snapshot.order.matchingcount = 1;
        snapshot.failure = "replacement failed".into();
        model.reduce_event(ApplicationEvent::ExploreExploreFailed(
            crate::generated::ExploreFailed {
                snapshot,
                detail: "replacement failed".into(),
            },
        ));

        assert_eq!(model.notices.len(), 1);
        assert_eq!(
            model.notices.latest().unwrap().severity,
            crate::view_model::notices::Severity::Warning
        );
        assert_eq!(
            model.explore.presentation_state(),
            ExplorePresentationState::Populated
        );
    }

    #[test]
    fn sent_method_failure_cannot_surface_over_a_newer_desired_method() {
        let mut model = bootstrapped();
        let mut explore = explore_snapshot();
        explore.mode = crate::generated::ExploreMode::Detail;
        explore.selectedimage = Some(0);
        explore.ready = true;
        explore.dataset.identity = 1;
        let image = crate::generated::ExploreImageMetadata::fixture(
            &explore,
            visual_frame(PresentationSourceKind::Explore, 1),
        );
        crate::presentation_surface::reset_test_releases();
        super::super::test_support::draw_surface(super::super::test_support::offer_explore(
            &image, 1,
        ));
        let first = crate::generated::UpscaleRequest {
            source: image.frame.clone(),
            document: image.document.clone(),
            kernel: crate::generated::UpscaleKernel::Default,
        };
        let second = crate::generated::UpscaleRequest {
            kernel: crate::generated::UpscaleKernel::ShiftLut,
            ..first.clone()
        };
        model.explore.snapshot = Some(explore);
        let first_correlation = model
            .begin_intent(ApplicationIntentEndpoint::UpscaleStart)
            .unwrap();
        model.sent_upscale = Some(first.clone());
        model.request_upscale(second.clone());
        let mut snapshot = model.upscale_snapshot.clone().unwrap();
        snapshot.revision += 1;
        model.reduce_event(ApplicationEvent::UpscaleUpscaleFailed(
            crate::generated::UpscaleFailed {
                snapshot: snapshot.clone(),
                detail: "superseded Basic failure".into(),
                request: Some(first),
                kind: crate::generated::UpscaleFailureKind::Failed,
            },
        ));
        assert!(model.notices.is_empty());
        assert!(model.sent_upscale.is_none());
        assert_eq!(model.requested_upscale.as_ref(), Some(&second));
        model.reduce_reply(
            first_correlation,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Failed,
                detail: "superseded Basic admission failure".into(),
            }),
        );
        assert!(model.notices.is_empty());
        assert!(!model.has_pending(ApplicationIntentEndpoint::UpscaleStart));
        model.sent_upscale = Some(second.clone());
        snapshot.revision += 1;
        snapshot.ready = true;
        snapshot.kernel = second.kernel;
        snapshot.methods[1].available = true;
        snapshot.methods[1].completed = Some(second.clone());
        model.reduce_event(ApplicationEvent::UpscaleUpscaleChanged(
            crate::generated::UpscaleChanged { snapshot },
        ));
        assert!(model.notices.is_empty());
        assert_eq!(model.requested_upscale.as_ref(), Some(&second));
    }

    #[test]
    fn duplicate_upscale_failure_preserves_a_later_error() {
        let mut model = bootstrapped();
        let mut snapshot = model.upscale_snapshot.clone().unwrap();
        snapshot.revision += 1;
        let event = ApplicationEvent::UpscaleUpscaleFailed(crate::generated::UpscaleFailed {
            snapshot,
            detail: "upscale failed".into(),
            request: None,
            kind: crate::generated::UpscaleFailureKind::Failed,
        });

        model.reduce_event(event.clone());
        assert_eq!(model.notices.latest().unwrap().detail, "upscale failed");

        let later = UiError::transport("later transport failure");
        model.report_error(Origin::Transport, later.clone());
        model.reduce_event(event);
        assert_eq!(
            model.notices.latest().map(|notice| &notice.error),
            Some(&later)
        );
    }

    #[test]
    fn preview_and_detail_replies_install_authoritative_state_and_stale_events_do_not_rewind_it() {
        let mut model = bootstrapped();
        let mut preview = explore_snapshot();
        preview.revision += 10;
        preview.ready = true;
        preview.augmentation.enabled = true;
        preview.augmentation.seed = 7;
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ExploreRerollAugmentation)
            .unwrap();
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::ExploreRerollAugmentation(preview.clone())),
        );
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().augmentation.seed,
            7
        );

        let mut detail = preview.clone();
        detail.revision += 1;
        detail.detail.showoriginaldimensions = true;
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ExploreUpdateDetail)
            .unwrap();
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::ExploreUpdateDetail(detail.clone())),
        );
        let mut stale = preview;
        stale.augmentation.seed = 2;
        stale.detail.showoriginaldimensions = false;
        model.reduce_event(ApplicationEvent::ExploreExploreChanged(
            crate::generated::ExploreChanged { snapshot: stale },
        ));
        let installed = model.explore.snapshot.as_ref().unwrap();
        assert_eq!(installed.revision, detail.revision);
        assert_eq!(installed.augmentation.seed, 7);
        assert!(installed.detail.showoriginaldimensions);
    }

    #[test]
    fn no_dataset_toggle_changes_only_from_the_authoritative_reply() {
        let mut model = bootstrapped();
        crate::presentation_surface::reset_test_releases();
        let physical = crate::view_model::test_support::current_explore_frame;
        let before_frame = physical();
        assert!(before_frame.is_none());
        let before = model.explore.snapshot.clone().unwrap();
        assert!(!before.ready);
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ExploreUpdateAugmentation)
            .unwrap();
        assert_eq!(model.explore.snapshot.as_ref().unwrap(), &before);

        let mut returned = before.clone();
        returned.revision += 1;
        returned.augmentation.enabled = !before.augmentation.enabled;
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::ExploreUpdateAugmentation(
                returned.clone(),
            )),
        );
        let installed = model.explore.snapshot.as_ref().unwrap();
        assert_eq!(installed, &returned);
        assert_eq!(physical(), before_frame);
        assert_eq!(installed.augmentation.seed, before.augmentation.seed);
        assert!(!installed.ready);
    }
}

impl ApplicationModel {
    /// Merge export progress by revision when a dataset snapshot is present and update notices.
    fn install_explore_export(
        &mut self,
        state: crate::generated::ExploreExportState,
    ) -> Result<(), UiError> {
        let Some(snapshot) = self.explore.snapshot.as_mut() else {
            return Ok(());
        };
        let result = super::reduction::merge_record(
            &mut snapshot.datasetexport,
            state,
            |value| value.revision,
            "Explore export",
        );
        self.observe_explore();
        result.map(|_| ())
    }
    /// Report export failure separately from dataset errors and retained-preview warnings.
    pub(super) fn observe_explore(&mut self) {
        if let Some(state) = &self.explore.snapshot {
            self.notices.condition(
                Origin::ExploreExport,
                state.datasetexport.status == crate::generated::ExploreExportStatus::Failed,
                || {
                    failure(format!(
                        "Explore dataset export failed: {}",
                        state.datasetexport.failure
                    ))
                },
            );
            self.notices.owned_condition(
                Origin::Explore,
                state.dataset.identity,
                !state.failure.is_empty(),
                || {
                    if state.ready {
                        warning("Explore preview unavailable", state.failure.clone())
                    } else {
                        failure(state.failure.clone())
                    }
                },
            );
        }
    }
    /// Merge by upscale revision and update the notice frontier for accepted observations.
    fn install_upscale_snapshot(
        &mut self,
        value: crate::generated::UpscaleSnapshot,
    ) -> Result<Observation, UiError> {
        let observation = merge_observation(
            &mut self.upscale_snapshot,
            value,
            |snapshot| snapshot.revision,
            "Upscale",
        )?;
        if observation != Observation::Stale {
            self.notices.terminal(
                Origin::Upscale,
                0,
                self.upscale_snapshot
                    .as_ref()
                    .expect("installed Upscale snapshot")
                    .revision,
                || None,
            );
        }
        Ok(observation)
    }
}
