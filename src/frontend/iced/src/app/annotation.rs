use super::*;

impl App {
    pub(super) fn drain_review_preview(&mut self) {
        if let Some(req) = self.workspace.review_editor().next_assist(&self.model) {
            self.submit_annotation_review(crate::view::annotation::ReviewAction::Assist(req));
        }
    }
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
                self.submit_intent(
                    ApplicationIntentEndpoint::AnnotationLoad,
                    move |correlation| {
                        crate::generated::encode_annotation_Load(
                            correlation,
                            crate::generated::AnnotationLoad { source },
                        )
                    },
                );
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
                self.submit_intent(
                    ApplicationIntentEndpoint::AnnotationSave,
                    move |correlation| {
                        crate::generated::encode_annotation_Save(
                            correlation,
                            AnnotationSave { destination },
                        )
                    },
                );
            }
            crate::view::annotation::Outcome::StopRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::AnnotationStop);
                if self.model.annotation_stop_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::AnnotationStop,
                        crate::generated::encode_annotation_Stop,
                    );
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
                    if self.submit_intent(
                        ApplicationIntentEndpoint::AnnotationEdit,
                        move |correlation| {
                            crate::generated::encode_annotation_Edit(correlation, request)
                        },
                    ) {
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
                self.submit_intent(ApplicationIntentEndpoint::AnnotationRefine, move |id| {
                    encode_annotation_Refine(id, request)
                })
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
                let mut correlation = 0;
                let ok = self.submit_intent(ApplicationIntentEndpoint::AnnotationAssist, |id| {
                    correlation = id;
                    encode_annotation_Assist(id, request)
                });
                self.workspace
                    .review_editor()
                    .assist_sent(ok.then_some(correlation));
                ok
            }
            ReviewAction::Inspect(request) => {
                self.model.annotation.select_candidate(request.clone());
                let mut correlation = 0;
                let submitted =
                    self.submit_intent(ApplicationIntentEndpoint::AnnotationReadCandidate, |id| {
                        correlation = id;
                        encode_annotation_ReadCandidate(id, request.clone())
                    });
                if submitted {
                    self.model.annotation.candidate_submitted(correlation);
                }
                submitted
            }
            ReviewAction::Save(target) => self.submit_intent(
                ApplicationIntentEndpoint::AnnotationSaveTrainingSample,
                move |id| encode_annotation_SaveTrainingSample(id, target),
            ),
            ReviewAction::Confirm(receipt) => self.submit_intent(
                ApplicationIntentEndpoint::AnnotationConfirmTrainingSample,
                move |id| encode_annotation_ConfirmTrainingSample(id, receipt),
            ),
        }
    }

    pub(super) fn open_annotation(&mut self) -> bool {
        self.submit_annotation_open(
            self.model.selected_detail_source(),
            self.model.annotation_open_available(),
        )
    }

    pub(super) fn copy_viewer_to_annotation(&mut self) -> bool {
        self.submit_annotation_open(
            self.model
                .viewer_annotation_request(self.workspace.active()),
            self.model.annotation_import_available(),
        )
    }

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
                UiError::presentation("Annotation requires a current typed visual source"),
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
        let submitted = self.submit_intent(
            ApplicationIntentEndpoint::AnnotationOpen,
            move |correlation| crate::generated::encode_annotation_Open(correlation, request),
        );
        if submitted
            && let (Some(integration), Some((request, epoch))) =
                (self.integration.as_mut(), observed)
        {
            integration.observe_annotation_open(request, epoch);
        }
        submitted
    }
}
