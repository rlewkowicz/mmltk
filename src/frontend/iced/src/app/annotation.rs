use super::*;

/// Deferred transfer of an analyzed Live result into the annotation editor.
pub(super) struct LiveImport {
    /// Capture geometry that the newly held image must still match.
    geometry: crate::generated::LiveFrameGeometry,
    /// Annotation parameters awaiting substitution of the held frame.
    request: AnnotationOpen,
    /// Outstanding hold correlation, cleared once the matching request is accepted.
    correlation: Option<u64>,
    /// Selection observed before the hold, used to reject stale results.
    previous_hold: u64,
}

impl App {
    /// Handle a following Live image by requesting a stable hold without stopping capture,
    /// including busy refusals.
    pub(super) fn hold_live_for_annotation(&mut self) -> bool {
        use crate::generated::{LiveHoldPhase, PresentationSourceKind};
        if self.workspace.active() != FeatureId::Live {
            return false;
        }
        if self.live_annotation.is_some() {
            return true;
        }
        // Only the geometry is needed to request a hold. A slot may already
        // have retired. Import still waits for an exact, readable held draw.
        let Some((surface, image)) = self.model.drawn_live_image() else {
            return false;
        };
        let Some(state) = self.model.live_snapshot.as_ref() else {
            return false;
        };
        if !state.running || !image.analyzed || state.hold == LiveHoldPhase::Held {
            return false;
        }
        let mut pending = LiveImport {
            geometry: image.capture.clone(),
            request: surface.annotation_request(&image.frame),
            correlation: None,
            previous_hold: state.heldselection,
        };
        debug_assert_eq!(
            pending.request.source.source.kind,
            PresentationSourceKind::Live
        );
        if self.settings.has_local_edits()
            || !self.model.annotation_import_available()
            || !self.model.live_edit_dispatch_available()
            || state.cancellationrequested
            || state.admittedmodel.is_none()
            || state.hold != LiveHoldPhase::Following
        {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::AnnotationOpen,
                UiError::busy("Wait for Live to finish changing before holding an image."),
            );
            return true;
        }
        if let Some(correlation) =
            self.submit_intent(request::LiveHold(crate::generated::LiveHoldRequest {
                frame: None,
            }))
        {
            pending.correlation = Some(correlation);
            self.live_annotation = Some(pending);
        }
        true
    }

    /// Clear a matching accepted correlation or discard the pending import on rejection.
    pub(super) fn settle_annotation_hold(&mut self, correlation: u64, accepted: bool) {
        if let Some(pending) = self.live_annotation.as_mut()
            && pending.correlation == Some(correlation)
        {
            if accepted {
                pending.correlation = None;
            } else {
                self.live_annotation = None;
            }
        }
    }

    /// Wait for the matching held draw and switch pages only after admitting its annotation import.
    pub(super) fn advance_live_annotation(&mut self) -> Task<Message> {
        use crate::generated::{LiveCaptureMode, LiveHoldPhase};
        let Some(pending) = self.live_annotation.as_ref() else {
            return Task::none();
        };
        let state = self.model.live_snapshot.as_ref();
        if self.workspace.active() != FeatureId::Live
            || self.model.connection != crate::view_model::ConnectionState::Connected
            || state.is_none_or(|state| {
                !state.running
                    || state.cancellationrequested
                    || !state.capture.matches_source(&pending.geometry)
                    || state.capture.mode != LiveCaptureMode::Processing
            })
        {
            self.live_annotation = None;
            return Task::none();
        }
        let state = state.unwrap();
        if pending.correlation.is_some() || state.hold == LiveHoldPhase::Next {
            return Task::none();
        }
        if state.hold != LiveHoldPhase::Held || state.heldselection == pending.previous_hold {
            self.live_annotation = None;
            return Task::none();
        }
        let Some(draw) = self.model.live_draw() else {
            return Task::none();
        };
        let Some(image) = draw.held() else {
            return Task::none();
        };
        if image.capture != pending.geometry
            || image.frame.extent != pending.request.source.extent
            || image.frame.content != pending.request.source.content
        {
            self.live_annotation = None;
            self.model.report_admission_error(
                ApplicationIntentEndpoint::AnnotationOpen,
                UiError::presentation("The Live crop changed before its held image was ready."),
            );
            return Task::none();
        }
        let frame = image.frame.clone();
        let mut request = self.live_annotation.take().unwrap().request;
        request.source = frame;
        let request = self.model.profiled_annotation(request);
        if self.submit_annotation_open(Some(request), self.model.annotation_import_available()) {
            return self.transition_page(FeatureId::Annotate);
        }
        Task::none()
    }

    /// Submit the review editor's next eligible assistance preview.
    pub(super) fn drain_review_preview(&mut self) {
        if let Some(req) = self.workspace.review_editor().next_assist(&self.model) {
            self.submit_annotation_review(crate::view::annotation::ReviewAction::Assist(req));
        }
    }
    /// Translate annotation editor outcomes into requests, local changes and navigation tasks.
    pub(super) fn on_annotation(
        &mut self,
        outcome: crate::view::annotation::Outcome,
    ) -> Task<Message> {
        match outcome {
            crate::view::annotation::Outcome::ReturnLive => {
                return self.transition_page(FeatureId::Live);
            }
            crate::view::annotation::Outcome::PreviewQueued => self.drain_review_preview(),
            crate::view::annotation::Outcome::ShortcutRequested(shortcut) => {
                if self.status.open || self.modal_active() {
                    return Task::none();
                }
                let interaction_revision = self.interaction_revision;
                return iced::widget::operation::is_focused(
                    crate::generated::constraint_uiannotationbrushradius()
                        .stable_field_id
                        .to_string(),
                )
                .map(move |focused| {
                    Message::Workspace(crate::view::router::Message::Annotation(
                        crate::view::annotation::Message::ShortcutResolved {
                            shortcut: shortcut.clone(),
                            interaction_revision,
                            focused,
                        },
                    ))
                });
            }
            crate::view::annotation::Outcome::Review(action) => {
                self.submit_annotation_review(action);
            }
            crate::view::annotation::Outcome::OpenRequested => {
                let _ = self.open_annotation();
            }
            crate::view::annotation::Outcome::LoadRequested => {
                if self.settings.has_local_edits() || !self.model.annotation_save_available() {
                    return Task::none();
                }
                let Some(settings) = self.model.settings_snapshot.as_ref() else {
                    return Task::none();
                };
                let source = settings.settingsstate.workflows.annotate.outputdir.clone();
                let _ =
                    self.submit_intent(request::AnnotationLoad(crate::generated::AnnotationLoad {
                        source,
                    }));
            }
            crate::view::annotation::Outcome::SaveRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::AnnotationSave);
                if self.settings.has_local_edits() || !self.model.annotation_save_available() {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationSave,
                        UiError::busy("Annotation is unavailable or already changing state."),
                    );
                    return Task::none();
                }
                if self.settings.has_local_edits() {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationSave,
                        UiError::busy("Wait for Annotation settings to finish saving."),
                    );
                    return Task::none();
                }
                let Some(settings) = self.model.settings_snapshot.as_ref() else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationSave,
                        UiError::invalid("Annotation settings are not installed yet."),
                    );
                    return Task::none();
                };
                let Some(_snapshot) = self.model.annotation.snapshot.as_ref() else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationSave,
                        UiError::invalid("Annotation has no current typed workspace."),
                    );
                    return Task::none();
                };
                let destination = settings.settingsstate.workflows.annotate.outputdir.clone();
                let _ = self.submit_intent(request::AnnotationSave(AnnotationSave { destination }));
            }
            crate::view::annotation::Outcome::StopRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::AnnotationStop);
                if self.model.annotation_stop_available() {
                    let _ = self.submit_intent(request::AnnotationStop);
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationStop,
                        UiError::busy("Annotation is not running or is already stopping."),
                    );
                }
            }
            crate::view::annotation::Outcome::DialogRequested(field_id) => {
                self.open_dialog(field_id);
            }
            crate::view::annotation::Outcome::EditRequested(request) => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::AnnotationEdit);
                if self.model.annotation_edit_available() {
                    if self
                        .submit_intent(request::AnnotationEdit(request))
                        .is_some()
                    {
                        self.workspace.rebase_annotation(&self.model);
                    }
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationEdit,
                        UiError::busy("Annotation is unavailable or already changing state."),
                    );
                }
            }
            crate::view::annotation::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    /// Check required drawn frames and submit a review operation, reporting whether it was queued.
    pub(super) fn submit_annotation_review(
        &mut self,
        action: crate::view::annotation::ReviewAction,
    ) -> bool {
        use crate::generated::*;
        use crate::view::annotation::ReviewAction;
        match action {
            ReviewAction::Refine(request) => {
                let source = &request.source;
                if self
                    .model
                    .live_snapshot
                    .as_ref()
                    .is_none_or(|live| live.heldselection != request.hold)
                    || self
                        .model
                        .live_draw()
                        .as_ref()
                        .and_then(|draw| draw.held())
                        .is_none_or(|image| &image.frame != source)
                {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationRefine,
                        UiError::presentation("Refine requires the drawn held frame."),
                    );
                    return false;
                }
                self.submit_intent(request::AnnotationRefine(request))
                    .is_some()
            }
            ReviewAction::Assist(request) => {
                use AnnotationAssistOperation::{Apply, Pick, Seed};
                if matches!(request.operation, Pick | Seed | Apply)
                    && (self.workspace.active() != FeatureId::Annotate
                        || !crate::presentation_surface::annotation_draw_matches(
                            &request.drawn,
                            (request.operation == Apply).then_some(request.target.reciperevision),
                        ))
                {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::AnnotationAssist,
                        UiError::presentation(
                            "Wait for the requested Annotation image and selection to be drawn.",
                        ),
                    );
                    self.workspace.review_editor().assist_sent(None);
                    return false;
                }
                let submitted = self.submit_intent(request::AnnotationAssist(request));
                self.workspace.review_editor().assist_sent(submitted);
                submitted.is_some()
            }
            ReviewAction::Inspect(request) => {
                self.model.annotation.select_candidate(request.clone());
                let submitted = self.submit_intent(request::AnnotationReadCandidate(request));
                if let Some(correlation) = submitted {
                    self.model.annotation.candidate_submitted(correlation);
                }
                submitted.is_some()
            }
            ReviewAction::Save(target) => self
                .submit_intent(request::AnnotationSaveTrainingSample(target))
                .is_some(),
            ReviewAction::Confirm(receipt) => self
                .submit_intent(request::AnnotationConfirmTrainingSample(receipt))
                .is_some(),
        }
    }

    /// Attempt to open the selected detail image when the model permits annotation.
    pub(super) fn open_annotation(&mut self) -> bool {
        self.submit_annotation_open(
            self.model.selected_detail_source(),
            self.model.annotation_open_available(),
        )
    }

    /// Switch to Annotate only if the viewer import was submitted.
    pub(super) fn copy_viewer_to_annotation(&mut self) -> Task<Message> {
        if self.submit_viewer_annotation() {
            return self.transition_page(FeatureId::Annotate);
        }
        Task::none()
    }

    /// Request annotation of the current workspace's viewer image when imports are available.
    pub(super) fn submit_viewer_annotation(&mut self) -> bool {
        self.submit_annotation_open(
            self.model
                .viewer_annotation_request(self.workspace.active()),
            self.model.annotation_import_available(),
        )
    }

    /// Reject busy settings and missing images, then submit and report an admitted open to
    /// integration observers.
    fn submit_annotation_open(&mut self, request: Option<AnnotationOpen>, available: bool) -> bool {
        self.model
            .begin_admission(ApplicationIntentEndpoint::AnnotationOpen);
        if self.settings.has_local_edits() || !available {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::AnnotationOpen,
                UiError::busy("Annotation is unavailable or already changing state."),
            );
            return false;
        }
        let Some(request) = request else {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::AnnotationOpen,
                UiError::presentation(
                    "No image is ready to annotate. Wait for the image to appear and try again.",
                ),
            );
            return false;
        };
        let observed = self.integration.as_ref().map(|_| {
            (
                request.clone(),
                self.model
                    .annotation
                    .snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.inputdocumentepoch),
            )
        });
        let submitted = self
            .submit_intent(request::AnnotationOpen(request))
            .is_some();
        if submitted
            && let (Some(integration), Some((request, epoch))) =
                (self.integration.as_mut(), observed)
        {
            integration.observe_annotation_open(request, epoch);
        }
        submitted
    }
}
