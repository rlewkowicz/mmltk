use super::notices::{Origin, failure, warning};
use crate::generated::{ExploreClassSelection, ExploreClassSelectionMode, ExploreViewState};

impl ExploreViewState {
    pub(crate) const fn gallery_column_range() -> std::ops::RangeInclusive<i32> {
        let bounds = crate::generated::constraint_workflowsexploregridwidth();
        let minimum = bounds.minimum.expect("Explore column minimum") as i32;
        let maximum = bounds.maximum.expect("Explore column maximum") as i32;
        minimum..=maximum
    }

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

#[derive(Debug, Clone, Default)]
pub struct ExploreModel {
    pub snapshot: Option<crate::generated::ExploreSnapshot>,
    pub desired_overlay: Option<crate::generated::ExploreOverlay>,
    pub desired_filter: Option<crate::generated::ExploreFilterUpdate>,
    pub desired_augmentation: Option<crate::generated::ExploreAugmentationUpdate>,
    pub desired_detail: Option<crate::generated::ExploreDetailUpdate>,
    pub desired_selection: Option<u32>,
    pub requested_selection: Option<u32>,
    pub navigation_offset: i64,
    pub desired_open: bool,
    pub desired_close: bool,
    pub desired_reroll: bool,
    pub desired_augmentation_reroll: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ExplorePresentationState {
    Loading,
    Empty,
    Error,
    Populated,
}

impl ExploreModel {
    pub(crate) fn class_count(&self) -> usize {
        self.snapshot
            .as_ref()
            .map_or(0, |snapshot| snapshot.dataset.classnames.len())
    }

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

    pub fn reset_transport(&mut self) {
        let snapshot = self.snapshot.take();
        *self = Self {
            snapshot,
            ..Self::default()
        };
    }
}

use super::{
    ApplicationEvent, ApplicationIntentEndpoint, ApplicationModel, ApplicationReply, Observation,
    PresentationSourceKind, UiError, UiErrorKind, merge_observation,
};

impl crate::generated::ExploreApplicationProjection<UiError> for ApplicationModel {
    fn project_explore_snapshot(
        &mut self,
        value: crate::generated::ExploreSnapshot,
    ) -> Result<(), UiError> {
        self.install_explore_snapshot(value, true).map(|_| ())
    }

    fn project_explore_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::ExploreExploreExportChanged(value) => {
                self.install_explore_export(value.snapshot);
            }
            ApplicationEvent::ExploreExploreChanged(value) => {
                match self.install_explore_snapshot(value.snapshot, false) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed) => {
                        if self.presentation_model.foreground()
                            == Some(PresentationSourceKind::Explore)
                        {
                            self.set_foreground_visual(Some(PresentationSourceKind::Explore));
                        }
                    }
                    Ok(Observation::Current | Observation::Stale) => {}
                }
            }
            ApplicationEvent::ExploreExploreFailed(value) => {
                let retained_product = value.snapshot.ready;
                let owner = value.snapshot.dataset.identity;
                match self.install_explore_snapshot(value.snapshot, false) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Stale) => {}
                    Ok(Observation::Installed | Observation::Current) => {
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
            _ => unreachable!("generated Explore dispatch supplied another system event"),
        }
    }

    fn project_explore_reply(&mut self, correlation: u64, reply: ApplicationReply) {
        let endpoint = self.pending_intent(correlation);
        let (snapshot, bootstrap) = match reply {
            ApplicationReply::ExploreStartExport(state)
            | ApplicationReply::ExploreCancelExport(state) => {
                self.install_explore_export(state);
                return;
            }
            ApplicationReply::ExploreOpen(snapshot) => (snapshot, true),
            ApplicationReply::ExploreUpdateFilter(snapshot) => {
                if endpoint != Some(ApplicationIntentEndpoint::ExploreUpdateFilter) {
                    self.report_error(
                        crate::view_model::notices::Origin::Protocol,
                        UiError::protocol(
                            "Explore filter reply did not match its pending endpoint",
                        ),
                    );
                    return;
                }
                (snapshot, false)
            }
            ApplicationReply::ExploreReroll(snapshot)
            | ApplicationReply::ExploreUpdateOverlay(snapshot)
            | ApplicationReply::ExploreUpdateAugmentation(snapshot)
            | ApplicationReply::ExploreRerollAugmentation(snapshot)
            | ApplicationReply::ExploreUpdateDetail(snapshot)
            | ApplicationReply::ExploreSelect(snapshot)
            | ApplicationReply::ExploreNavigate(snapshot)
            | ApplicationReply::ExploreCloseDetail(snapshot)
            | ApplicationReply::ExploreStop(snapshot) => (snapshot, false),
            _ => unreachable!("generated Explore dispatch supplied another system reply"),
        };
        if let Err(error) = self.install_explore_snapshot(snapshot, bootstrap) {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
}

impl crate::generated::UpscaleApplicationProjection<UiError> for ApplicationModel {
    fn project_upscale_snapshot(
        &mut self,
        value: crate::generated::UpscaleSnapshot,
    ) -> Result<(), UiError> {
        self.install_upscale_snapshot(value).map(|_| ())
    }

    fn project_upscale_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::UpscaleUpscaleChanged(value) => {
                match self.install_upscale_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed) => {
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
                    Ok(Observation::Current | Observation::Stale) => {}
                }
            }
            ApplicationEvent::UpscaleUpscaleFailed(value) => {
                let generation = value.snapshot.revision;
                let current_failure = value.kind == crate::generated::UpscaleFailureKind::Physical
                    || value.request.is_none()
                    || value.request.as_ref() == self.requested_upscale.as_ref();
                match self.install_upscale_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed | Observation::Current) => {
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
                    Ok(Observation::Stale) => {}
                }
            }
            _ => unreachable!("generated Upscale dispatch supplied another system event"),
        }
    }

    fn project_upscale_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        match reply {
            ApplicationReply::UpscaleStart(snapshot) => {
                if let Err(error) = self.install_upscale_snapshot(snapshot) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
                if self.current_upscale().is_some() {
                    self.set_foreground_visual(Some(PresentationSourceKind::Upscale));
                }
            }
            ApplicationReply::UpscaleStop(()) => {}
            _ => unreachable!("generated Upscale dispatch supplied another system reply"),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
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

        model
            .install_explore_snapshot(original.clone(), false)
            .unwrap();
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
        model.install_explore_snapshot(browsed, false).unwrap();
        progress.revision += 1;
        progress.status = ExploreExportStatus::Succeeded;
        let mut delayed = original;
        delayed.datasetexport = progress.clone();
        model.install_explore_snapshot(delayed, false).unwrap();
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
    fn install_explore_export(&mut self, state: crate::generated::ExploreExportState) {
        let Some(snapshot) = self.explore.snapshot.as_mut() else {
            return;
        };
        if let Err(error) = super::reduction::merge_record(
            &mut snapshot.datasetexport,
            state,
            |value| value.revision,
            "Explore export",
        ) {
            self.report_error(Origin::Protocol, error);
        }
        self.observe_explore();
    }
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
