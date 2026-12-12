use super::*;
use crate::view_model::StartPreparation;

impl App {
    pub(super) fn settle_prediction_total(&mut self) -> Task<Message> {
        if !self.model.settings_edit_available() {
            return Task::none();
        }
        match crate::view::predict::output::settle_total(&self.model, self.settings.state_mut()) {
            Ok(schedule) => {
                self.model
                    .notices
                    .clear_condition(crate::view_model::notices::Origin::PredictionTotal);
                schedule.map_or_else(Task::none, |schedule| {
                    self.handle_settings_schedule(schedule)
                })
            }
            Err(detail) => {
                self.model.report_error(
                    crate::view_model::notices::Origin::PredictionTotal,
                    UiError::invalid(detail),
                );
                Task::none()
            }
        }
    }

    pub(super) fn on_workspace(&mut self, message: crate::view::router::Message) -> Task<Message> {
        if let crate::view::router::Message::Annotation(
            crate::view::annotation::Message::ShortcutResolved {
                interaction_revision,
                ..
            },
        ) = &message
        {
            if *interaction_revision != self.interaction_revision
                || self.interaction_revision == u64::MAX
                || self.status.open
                || self.modal_active()
            {
                return Task::none();
            }
        }
        if self.modal_active() && matches!(&message, crate::view::router::Message::Navigation(_)) {
            return Task::none();
        }
        if self.status.open
            && matches!(
                &message,
                crate::view::router::Message::Annotation(
                    crate::view::annotation::Message::Shortcut(_)
                )
            )
        {
            return Task::none();
        }

        let editor = match &message {
            crate::view::router::Message::Train(_) => FeatureId::Train,
            crate::view::router::Message::Validate(_) => FeatureId::Validate,
            crate::view::router::Message::Predict(_) => FeatureId::Predict,
            crate::view::router::Message::Live(_) => FeatureId::Live,
            crate::view::router::Message::Export(_) => FeatureId::Export,
            crate::view::router::Message::Explore(_) => FeatureId::Explore,
            crate::view::router::Message::Annotation(_) => FeatureId::Annotate,
            crate::view::router::Message::Navigation(_) => self.workspace.active(),
        };
        let outcome = match self
            .workspace
            .update(&mut self.model, &mut self.settings, message)
        {
            Ok(Some(outcome)) => outcome,
            Ok(None) => return Task::none(),
            Err(detail) => {
                self.model.report_error(
                    crate::view_model::notices::Origin::Editor(editor),
                    UiError::invalid(detail),
                );
                return Task::none();
            }
        };
        // Typed edits establish recovery for their editor. Pointer movement,
        // navigation and unrelated action buttons do not acknowledge an editor.
        if matches!(
            &outcome,
            crate::view::router::Outcome::Train(crate::view::train::Outcome::SettingsEdited(_))
                | crate::view::router::Outcome::Validate(
                    crate::view::validate::Outcome::SettingsEdited(_)
                )
                | crate::view::router::Outcome::Predict(
                    crate::view::predict::Outcome::SettingsEdited(_)
                )
                | crate::view::router::Outcome::Live(crate::view::live::Outcome::SettingsEdited(_))
                | crate::view::router::Outcome::Export(
                    crate::view::export::Outcome::SettingsEdited(_)
                )
                | crate::view::router::Outcome::Explore(
                    crate::view::explore::Outcome::SettingsEdited(_)
                        | crate::view::explore::Outcome::FilterEdited(_)
                        | crate::view::explore::Outcome::AugmentationUpdated(_)
                        | crate::view::explore::Outcome::DetailUpdated(_)
                        | crate::view::explore::Outcome::OverlayUpdated(_)
                )
                | crate::view::router::Outcome::Annotation(
                    crate::view::annotation::Outcome::SettingsEdited(_)
                        | crate::view::annotation::Outcome::EditRequested(_)
                )
        ) {
            self.model
                .notices
                .clear_condition(crate::view_model::notices::Origin::Editor(editor));
        }
        match outcome {
            crate::view::router::Outcome::FeatureSelected(feature) => {
                let task = self.transition_page(feature);
                if let Some(integration) = self.integration.as_mut() {
                    integration.observe_reporting(|reporting| {
                        reporting.observe_navigation_outcome(feature, self.workspace.active());
                    });
                }
                task
            }
            crate::view::router::Outcome::SettingsRequested => {
                self.settings.open();
                Task::none()
            }
            crate::view::router::Outcome::Train(outcome) => self.on_train(outcome),
            crate::view::router::Outcome::Validate(outcome) => self.on_validate(outcome),
            crate::view::router::Outcome::Predict(outcome) => self.on_predict(outcome),
            crate::view::router::Outcome::Live(outcome) => self.on_live(outcome),
            crate::view::router::Outcome::Export(outcome) => self.on_export(outcome),
            crate::view::router::Outcome::Explore(outcome) => self.on_explore(outcome),
            crate::view::router::Outcome::Annotation(outcome) => self.on_annotation(outcome),
        }
    }

    fn show_live_training(&mut self) {
        if let Some(train) = self.settings.draft().map(|draft| &draft.workflows.train) {
            self.model.workflow.output.start(
                train,
                self.model
                    .file_dialog
                    .as_ref()
                    .map(|dialog| dialog.generation),
            );
        } else {
            self.model.workflow.output.live();
        }
        self.workspace.sync_workflows(&mut self.model);
    }

    fn request_start(&mut self, feature: FeatureId) {
        if !self
            .settings
            .draft()
            .is_some_and(|draft| self.model.compute_start_available(draft, feature))
        {
            return;
        }
        let Some(inputs) = self
            .settings
            .draft()
            .and_then(|draft| crate::view_model::StartInputs::capture(draft, feature))
        else {
            return;
        };
        let resume_checkpoint = self.settings.draft().and_then(|draft| {
            let train = &draft.workflows.train;
            let continuation = &self.model.workflow.train_continuation;
            (feature == FeatureId::Train
                && continuation.matches(train)
                && !train.request.fromscratch
                && train.modelsource == crate::generated::ModelSelectionSource::Custom
                && continuation.mode == crate::view_model::ContinuationMode::Resume)
                .then(|| {
                    continuation
                        .checkpoint()
                        .filter(|checkpoint| checkpoint.resumable)
                        .map(|checkpoint| checkpoint.path.clone())
                })
                .flatten()
        });
        if feature == FeatureId::Train {
            self.show_live_training();
        }
        self.model.workflow.pending_start = Some(crate::view_model::PendingStart {
            feature,
            prediction_preview: crate::generated::PredictionRunPreview {
                labels: true,
                boxes: true,
                keypoints: self
                    .settings
                    .draft()
                    .unwrap()
                    .workflows
                    .predict
                    .showkeypoints,
                uncertainty: self
                    .settings
                    .draft()
                    .unwrap()
                    .workflows
                    .predict
                    .showuncertainty,
                masks: self
                    .settings
                    .draft()
                    .unwrap()
                    .workflows
                    .predict
                    .request
                    .includemasks,
                confidencethreshold: self
                    .settings
                    .draft()
                    .unwrap()
                    .workflows
                    .predict
                    .request
                    .threshold,
            },
            prediction_population: crate::view::predict::output::matching_count(
                &self.model,
                &self.settings.draft().unwrap().workflows.predict,
            )
            .unwrap_or(0),
            prediction_saving: {
                let predict = &self.settings.draft().unwrap().workflows.predict;
                let mut saving = predict.saving.clone();
                if let Some(count) =
                    crate::view::predict::output::matching_count(&self.model, predict)
                {
                    saving.compiledtotal = saving.compiledtotal.min(count);
                }
                saving
            },
            validation_preview: self.workspace.validation_preview(
                self.model.workflow.validation.as_ref(),
                self.settings
                    .draft()
                    .unwrap()
                    .workflows
                    .validate
                    .display
                    .clone(),
            ),
            inputs,
            preparation: if resume_checkpoint.is_some() {
                StartPreparation::ResumeQueued
            } else {
                StartPreparation::Waiting
            },
            resume_checkpoint,
        });
        self.settings.state_mut().debounce.disarm();
        self.flush_settings_edits();
        self.advance_start();
    }

    fn advance_training_selection(&mut self) {
        if self.settings_unsettled() {
            return;
        }
        let Some(train) = self.settings.draft().map(|draft| &draft.workflows.train) else {
            return;
        };
        let browse = self.model.file_dialog.as_ref().and_then(|dialog| {
            if !dialog.active
                && let Some(selection) = &dialog.selection
                && let crate::generated::FileDialogTarget::SettingsFieldTarget(target) = &selection.target
                && target.stableid == crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id
                && let crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(selected) = &selection.result
                && !train.output.automatic && selected.path == train.output.directory {
                Some(dialog.generation)
            } else { None }
        });
        if self.model.workflow.output.synchronize(
            train,
            self.model.workflow.training.as_ref(),
            browse,
        ) {
            self.workspace.sync_workflows(&mut self.model);
        }
        if !self.model.primary_action_active(FeatureId::Train)
            && let Some(saved) = self.model.workflow.output.saved_mut()
            && !saved.continuation_selected
            && let Some(opened) = &saved.run
        {
            let checkpoint = opened.checkpointpath.clone();
            saved.continuation_selected = true;
            if let Some(path) = checkpoint {
                match crate::view::workflow::model_card::select_artifact(
                    self.settings.state_mut(),
                    FeatureId::Train,
                    path,
                ) {
                    Ok(schedule) => {
                        self.model.workflow.train_continuation.refresh_requested = true;
                        let _ = self.handle_settings_schedule(schedule);
                    }
                    Err(detail) => self.model.report_error(
                        crate::view_model::notices::Origin::Editor(FeatureId::Train),
                        UiError::invalid(detail),
                    ),
                }
                return;
            }
        }
        let train = &self.settings.draft().unwrap().workflows.train;
        // A deliberate selection waits for admitted restoration/model replies
        // to settle before replacing the continuation selection.
        if self.model.workflow.train_continuation.refresh_requested
            && (self.model.workflow.pending_start.is_some() || self.model.training_family_pending())
        {
            return;
        }
        let restoring = self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                matches!(
                    pending.preparation,
                    StartPreparation::Restoring { .. } | StartPreparation::Restored
                )
            });
        if !restoring && !self.model.workflow.train_continuation.matches(train) {
            let bootstrap = self.model.workflow.train_continuation.selection.is_none()
                && !self.model.workflow.train_continuation.refresh_requested;
            self.model.workflow.train_continuation.select(train);
            if bootstrap
                && self
                    .model
                    .workflow
                    .training
                    .as_ref()
                    .is_some_and(|snapshot| {
                        snapshot.inspection.status
                            == crate::generated::TrainingInspectionStatus::Running
                    })
            {
                self.model.workflow.train_continuation.cancel_needed = true;
            }
            // A reconnect may recover an inspection that already settled natively.
            if bootstrap
                && !train.request.fromscratch
                && train.modelsource == crate::generated::ModelSelectionSource::Custom
                && let Some(snapshot) = &self.model.workflow.training
                && snapshot.inspection.path == train.request.weightspath
                && snapshot.inspection.status != crate::generated::TrainingInspectionStatus::Idle
            {
                self.model.workflow.train_continuation.cancel_needed = false;
                self.model.workflow.train_continuation.capability =
                    crate::view_model::CheckpointCapability::Pending {
                        request: None,
                        generation: Some(snapshot.inspection.generation),
                    };
                self.model
                    .workflow
                    .train_continuation
                    .observe(snapshot.inspection.clone());
            }
        }
        if self.model.training_family_pending() {
            return;
        }
        if !restoring
            && !train.request.fromscratch
            && train.modelsource == crate::generated::ModelSelectionSource::Custom
            && !train.request.weightspath.is_empty()
            && matches!(
                self.model.workflow.train_continuation.capability,
                crate::view_model::CheckpointCapability::Idle
            )
        {
            let path = train.request.weightspath.clone();
            let registered = self.model.register_intent(
                ApplicationIntentEndpoint::TrainingInspectCheckpoint,
                |correlation| {
                    crate::generated::encode_training_InspectCheckpoint(
                        correlation,
                        crate::generated::TrainingCheckpointQuery { path },
                    )
                },
            );
            if let Ok(intent) = &registered {
                self.model
                    .workflow
                    .train_continuation
                    .begin(intent.correlation);
            }
            self.submit_registered_intent(
                ApplicationIntentEndpoint::TrainingInspectCheckpoint,
                registered,
            );
            return;
        }
        if !restoring && self.model.workflow.train_continuation.cancel_needed {
            let registered = self.model.register_intent(
                ApplicationIntentEndpoint::TrainingCancelCheckpointInspection,
                crate::generated::encode_training_CancelCheckpointInspection,
            );
            if registered.is_ok() {
                self.model.workflow.train_continuation.cancel_needed = false;
            }
            self.submit_registered_intent(
                ApplicationIntentEndpoint::TrainingCancelCheckpointInspection,
                registered,
            );
            return;
        }
        if self.model.workflow.pending_start.is_some() {
            return;
        }
        let Some(saved) = self.model.workflow.output.saved() else {
            return;
        };
        if !matches!(saved.load, crate::view_model::HistoryLoad::Idle) {
            return;
        }
        if saved.run.is_none() {
            let directory = saved.directory.clone();
            let registered = self.model.register_intent(
                ApplicationIntentEndpoint::TrainingOpenRun,
                |correlation| {
                    crate::generated::encode_training_OpenRun(
                        correlation,
                        crate::generated::TrainingDirectoryQuery { directory },
                    )
                },
            );
            if let Ok(intent) = &registered {
                self.model.workflow.output.saved_mut().unwrap().load =
                    crate::view_model::HistoryLoad::Opening(intent.correlation);
            }
            self.submit_registered_intent(ApplicationIntentEndpoint::TrainingOpenRun, registered);
            return;
        }
        if let Some(run) = &saved.run
            && run.run.is_some()
            && saved.page.as_ref().is_none_or(|page| page.more)
        {
            let query = crate::generated::TrainingHistoryQuery {
                generation: run.generation,
                cursor: saved.page.as_ref().map_or(0, |page| page.nextcursor),
                count: 32,
            };
            let registered = self
                .model
                .register_intent(ApplicationIntentEndpoint::TrainingHistory, |correlation| {
                    crate::generated::encode_training_History(correlation, query)
                });
            if let Ok(intent) = &registered {
                self.model.workflow.output.saved_mut().unwrap().load =
                    crate::view_model::HistoryLoad::Paging(intent.correlation);
            }
            self.submit_registered_intent(ApplicationIntentEndpoint::TrainingHistory, registered);
        }
    }

    pub(super) fn advance_start(&mut self) {
        self.advance_training_selection();
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                matches!(
                    pending.preparation,
                    StartPreparation::Waiting | StartPreparation::ResumeQueued
                )
            })
        {
            self.flush_settings_edits();
        }
        let Some(pending) = self.model.workflow.pending_start.as_ref() else {
            return;
        };
        let feature = pending.feature;
        if pending.preparation.cancelled() {
            self.advance_start_cancellation();
            if self.model.workflow.pending_start.is_none()
                && self.model.workflow.train_continuation.refresh_requested
            {
                self.advance_training_selection();
            }
            return;
        }
        if self.workspace.active() != feature {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return;
        }
        if matches!(pending.preparation, StartPreparation::Restoring { .. }) {
            return;
        }
        if pending.preparation == StartPreparation::Restored {
            let Some(path) = pending.resume_checkpoint.as_ref() else {
                return;
            };
            if self.settings_unsettled()
                || self
                    .settings
                    .draft()
                    .is_none_or(|draft| draft.workflows.train.request.resumepath != *path)
            {
                return;
            }
            let inputs =
                crate::view_model::StartInputs::capture(self.settings.draft().unwrap(), feature)
                    .unwrap();
            let pending = self.model.workflow.pending_start.as_mut().unwrap();
            pending.inputs = inputs;
            pending.preparation = StartPreparation::Waiting;
            // Restored canonical input identity is deliberate; ordinary edits still cancel.
            let train = &self.settings.draft().unwrap().workflows.train;
            self.model.workflow.train_continuation.selection =
                Some(crate::generated::project_train_model_key(train));
            self.model.workflow.train_continuation.artifact =
                Some(train.request.weightspath.clone());
        }
        let pending = self.model.workflow.pending_start.as_ref().unwrap();
        let Some(draft) = self.settings.draft() else {
            return;
        };
        if !pending.inputs.matches(draft) {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return;
        }
        if self.settings_unsettled() {
            return;
        }
        if feature == FeatureId::Train && self.model.training_family_pending() {
            return;
        }
        if let Some(path) = pending.resume_checkpoint.clone()
            && pending.preparation == StartPreparation::ResumeQueued
        {
            let registered = self.model.register_intent(
                ApplicationIntentEndpoint::TrainingPrepareResume,
                |correlation| {
                    crate::generated::encode_training_PrepareResume(
                        correlation,
                        crate::generated::TrainingCheckpointQuery { path },
                    )
                },
            );
            if let Ok(intent) = &registered {
                self.model
                    .workflow
                    .pending_start
                    .as_mut()
                    .unwrap()
                    .preparation = StartPreparation::Restoring {
                    correlation: intent.correlation,
                    cancelled: false,
                };
            }
            if !self.submit_registered_intent(
                ApplicationIntentEndpoint::TrainingPrepareResume,
                registered,
            ) {
                self.model.workflow.pending_start = None;
            }
            return;
        }
        if self.model.model_request_pending() {
            return;
        }
        if pending.resume_checkpoint.is_none()
            && !self
                .model
                .model_selection_matches(self.settings.draft().unwrap(), feature)
        {
            let Some(snapshot) = self.model.model_snapshot.as_ref() else {
                return;
            };
            if snapshot.active {
                return;
            }
            if matches!(
                self.model
                    .workflow
                    .pending_start
                    .as_ref()
                    .unwrap()
                    .preparation,
                StartPreparation::Active { .. }
            ) {
                self.model.workflow.pending_start = None;
                return;
            }
            let Some(receipt) = self.model.workflow.model_selection_receipt(feature, draft) else {
                return;
            };
            let registered = self
                .model
                .register_model_select_intent(receipt, move |correlation| {
                    crate::generated::encode_model_Select(
                        correlation,
                        crate::generated::ModelSelectionRequest { workflow: feature },
                    )
                });
            if let Ok(intent) = &registered {
                self.model
                    .workflow
                    .pending_start
                    .as_mut()
                    .unwrap()
                    .preparation = StartPreparation::Selecting {
                    correlation: intent.correlation,
                    cancelled: false,
                };
            }
            if !self.submit_registered_intent(ApplicationIntentEndpoint::ModelSelect, registered) {
                self.model.workflow.pending_start = None;
            }
            return;
        }
        let pending = self.model.workflow.pending_start.take().unwrap();
        let resume_checkpoint = pending.resume_checkpoint;
        let validation_preview = pending.validation_preview;
        match feature {
            FeatureId::Train => {
                if let Some(path) = resume_checkpoint {
                    self.submit_intent(ApplicationIntentEndpoint::TrainingResume, |correlation| {
                        crate::generated::encode_training_Resume(
                            correlation,
                            crate::generated::TrainingCheckpointQuery { path },
                        )
                    })
                } else {
                    self.submit_intent(ApplicationIntentEndpoint::TrainingStart, |correlation| {
                        crate::generated::encode_training_Start(correlation, Train {})
                    })
                }
            }
            FeatureId::Validate => {
                self.submit_intent(ApplicationIntentEndpoint::ValidationStart, |correlation| {
                    crate::generated::encode_validation_Start(
                        correlation,
                        crate::generated::ValidateWorkflowIntent {
                            preview: validation_preview,
                        },
                    )
                })
            }
            FeatureId::Predict => {
                self.submit_intent(ApplicationIntentEndpoint::PredictStart, |correlation| {
                    crate::generated::encode_predict_Start(
                        correlation,
                        crate::generated::PredictWorkflowIntent {
                            preview: pending.prediction_preview,
                            saving: pending.prediction_saving,
                            compiledpopulation: pending.prediction_population,
                        },
                    )
                })
            }
            _ => false,
        };
    }

    fn advance_start_cancellation(&mut self) {
        let Some(pending) = self.model.workflow.pending_start.as_ref() else {
            return;
        };
        let feature = pending.feature;
        let (generation, stop_submitted) = match pending.preparation {
            StartPreparation::Active {
                generation,
                cancelled: true,
            } => (generation, false),
            StartPreparation::Stopping { generation, .. } => (generation, true),
            _ => return,
        };
        // Select and Stop share one native-system admission slot. A terminal
        // event may arrive first, but its registered reply must still settle.
        if self.model.model_request_pending() {
            return;
        }
        let Some(snapshot) = self.model.model_snapshot.as_ref() else {
            return;
        };
        if snapshot.generation != generation || !snapshot.active {
            self.model.workflow.pending_start = None;
            return;
        }
        if stop_submitted {
            return;
        }
        if snapshot.terminal.outcome
            == crate::generated::ModelSelectionOutcome::CancellationRequested
        {
            return;
        }
        let registered = self
            .model
            .register_model_stop_intent(feature, crate::generated::encode_model_Stop);
        if let Ok(intent) = &registered {
            self.model
                .workflow
                .pending_start
                .as_mut()
                .unwrap()
                .preparation = StartPreparation::Stopping {
                generation,
                correlation: intent.correlation,
            };
        }
        if !self.submit_registered_intent(ApplicationIntentEndpoint::ModelStop, registered) {
            self.model.workflow.pending_start = None;
        }
    }

    pub(super) fn guard_compute_start(
        &mut self,
        page: FeatureId,
        endpoint: ApplicationIntentEndpoint,
    ) -> bool {
        self.model.begin_admission(endpoint);
        let available = !self.settings.has_local_edits()
            && self
                .settings
                .draft()
                .is_some_and(|draft| self.model.compute_start_available(draft, page));
        if !available {
            self.model.report_admission_error(
                endpoint,
                if self.settings.has_local_edits()
                    || self.model.native_settings_unsettled()
                    || self.model.model_request_pending()
                    || self.model.compute_stop_available(page)
                    || self
                        .settings
                        .draft()
                        .is_some_and(|draft| self.model.model_selection_matches(draft, page))
                {
                    UiError::busy(
                        "Wait for typed inputs, model selection, and active operations to settle.",
                    )
                } else {
                    UiError::invalid("Prepare the current workflow model before starting.")
                },
            );
        }
        available
    }

    pub(super) fn guard_compute_stop(
        &mut self,
        page: FeatureId,
        endpoint: ApplicationIntentEndpoint,
    ) -> bool {
        self.model.begin_admission(endpoint);
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| pending.feature == page)
        {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return false;
        }
        let available = match page {
            FeatureId::Train => self.model.training_stop_available(),
            FeatureId::Validate | FeatureId::Predict | FeatureId::Export => {
                self.model.compute_stop_available(page)
            }
            FeatureId::Live | FeatureId::Annotate | FeatureId::Explore => false,
        };
        if !available {
            self.model.report_admission_error(
                endpoint,
                UiError::busy("The operation is inactive or already changing state."),
            );
            return false;
        }
        true
    }

    pub(super) fn request_model(&mut self, page: FeatureId) {
        self.model
            .begin_admission(ApplicationIntentEndpoint::ModelSelect);
        if self.settings.has_local_edits()
            || !self
                .settings
                .draft()
                .is_some_and(|draft| self.model.model_selection_available(draft, page))
        {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::ModelSelect,
                UiError::busy("Wait for settings and model activity to finish."),
            );
            return;
        }
        let workflow = page;
        let Some(receipt) = self
            .model
            .workflow
            .model_selection_receipt(workflow, self.settings.draft().unwrap())
        else {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::ModelSelect,
                UiError::invalid("Settings are not installed yet."),
            );
            return;
        };
        self.submit_model_select_intent(receipt, move |correlation| {
            crate::generated::encode_model_Select(
                correlation,
                crate::generated::ModelSelectionRequest { workflow },
            )
        });
    }

    pub(super) fn stop_model(&mut self, page: FeatureId) {
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                pending.feature == page && pending.preparation != StartPreparation::Waiting
            })
        {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return;
        }
        if self.model.model_stop_available() {
            self.submit_model_stop_intent(page, crate::generated::encode_model_Stop);
        }
    }

    fn on_model(
        &mut self,
        workflow: FeatureId,
        outcome: crate::view::workflow::model_card::Outcome,
    ) -> Task<Message> {
        let focus = matches!(
            outcome,
            crate::view::workflow::model_card::Outcome::ChooserDismissed(_)
        ) && self.workspace.active() == workflow
            && !self.modal_active()
            && !self.status.open;
        let focus = if focus {
            crate::view::workflow::model_card::focus_chooser(workflow)
        } else {
            Task::none()
        };
        match outcome {
            crate::view::workflow::model_card::Outcome::ChooserDismissed(None) => focus,
            crate::view::workflow::model_card::Outcome::ArtifactSelected(schedule) => {
                self.model
                    .notices
                    .clear_condition(crate::view_model::notices::Origin::Editor(workflow));
                if workflow == FeatureId::Train {
                    if let Some(saved) = self.model.workflow.output.saved_mut() {
                        saved.continuation_selected = true;
                    }
                    if self
                        .model
                        .workflow
                        .pending_start
                        .as_ref()
                        .is_some_and(|pending| pending.feature == FeatureId::Train)
                    {
                        self.model.workflow.cancel_start();
                    }
                    self.model.workflow.train_continuation.refresh_requested = true;
                }
                let task = self.handle_settings_schedule(schedule);
                self.advance_start();
                task
            }
            crate::view::workflow::model_card::Outcome::SettingsEdited(schedule)
            | crate::view::workflow::model_card::Outcome::ChooserDismissed(Some(schedule)) => {
                self.model
                    .notices
                    .clear_condition(crate::view_model::notices::Origin::Editor(workflow));
                Task::batch([self.handle_settings_schedule(schedule), focus])
            }
            crate::view::workflow::model_card::Outcome::BrowseRequested(target) => {
                self.open_model_dialog(target);
                Task::none()
            }
            crate::view::workflow::model_card::Outcome::PrepareRequested => {
                self.request_model(workflow);
                Task::none()
            }
            crate::view::workflow::model_card::Outcome::StopRequested => {
                self.stop_model(workflow);
                Task::none()
            }
        }
    }

    pub(super) fn on_train(&mut self, outcome: crate::view::train::Outcome) -> Task<Message> {
        match outcome {
            crate::view::train::Outcome::Output(message) => {
                use crate::view::train::output::Message as Output;
                match message {
                    Output::Auto(value) => {
                        let schedule = crate::view::workflow::output::automatic(
                            self.settings.state_mut(),
                            FeatureId::Train,
                            value,
                        );
                        return match schedule {
                            Ok(schedule) => self.handle_settings_schedule(schedule),
                            Err(error) => {
                                self.model.report_admission_error(
                                    ApplicationIntentEndpoint::SettingsUpdate,
                                    UiError::invalid(error),
                                );
                                Task::none()
                            }
                        };
                    }
                    Output::Browse(id) => self.open_dialog(id),
                }
            }
            crate::view::train::Outcome::Continuation(mode) => {
                if !self.model.settings_edit_available()
                    || self
                        .model
                        .current_native_operation(FeatureId::Train)
                        .is_some()
                    || self
                        .settings
                        .draft()
                        .is_none_or(|draft| draft.workflows.train.request.fromscratch)
                    || (mode == crate::view_model::ContinuationMode::Resume
                        && (!self.settings.draft().is_some_and(|draft| {
                            self.model
                                .workflow
                                .train_continuation
                                .matches(&draft.workflows.train)
                        }) || !self
                            .model
                            .workflow
                            .train_continuation
                            .checkpoint()
                            .is_some_and(|checkpoint| checkpoint.resumable)))
                {
                    return Task::none();
                }
                if self.model.workflow.train_continuation.mode == mode {
                    self.model.workflow.train_continuation.mode_chosen = true;
                    return Task::none();
                }
                self.model.workflow.cancel_start();
                self.model.workflow.train_continuation.mode = mode;
                self.model.workflow.train_continuation.mode_chosen = true;
            }

            crate::view::train::Outcome::CompileRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::DatasetCompile);
                if self.settings.has_local_edits() || !self.model.dataset_compile_available() {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::DatasetCompile,
                        UiError::busy("Dataset compilation is unavailable or already active."),
                    );
                } else {
                    self.submit_intent(ApplicationIntentEndpoint::DatasetCompile, |correlation| {
                        crate::generated::encode_dataset_Compile(correlation, Train {})
                    });
                }
            }
            crate::view::train::Outcome::Model(outcome) => {
                return self.on_model(FeatureId::Train, outcome);
            }
            crate::view::train::Outcome::StartRequested => {
                self.request_start(FeatureId::Train);
            }
            crate::view::train::Outcome::DatasetStopRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::DatasetStop);
                if self.model.dataset_stop_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::DatasetStop,
                        crate::generated::encode_dataset_Stop,
                    );
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::DatasetStop,
                        UiError::busy("Dataset compilation is inactive or already changing state."),
                    );
                }
            }
            crate::view::train::Outcome::TrainingStopRequested => {
                if self
                    .guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop)
                {
                    self.submit_intent(ApplicationIntentEndpoint::TrainingStop, |correlation| {
                        crate::generated::encode_training_Stop(correlation, Train {})
                    });
                }
            }
            crate::view::train::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::train::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
            crate::view::train::Outcome::QueryOffersRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::TrainingQuery);
                if !self.settings_unsettled() && self.model.provider_query_available() {
                    self.submit_intent(ApplicationIntentEndpoint::TrainingQuery, |correlation| {
                        crate::generated::encode_training_Query(
                            correlation,
                            crate::generated::ProviderQueryIntent {},
                        )
                    });
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::TrainingQuery,
                        UiError::busy("Provider query is unavailable."),
                    );
                }
            }
            crate::view::train::Outcome::ClearOffersRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::TrainingClear);
                if self.model.provider_clear_available() {
                    self.submit_intent(ApplicationIntentEndpoint::TrainingClear, |correlation| {
                        crate::generated::encode_training_Clear(
                            correlation,
                            crate::generated::ProviderClearIntent {},
                        )
                    });
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::TrainingClear,
                        UiError::busy(
                            "Provider offers are unavailable or cancellation is already requested.",
                        ),
                    );
                }
            }
            crate::view::train::Outcome::OfferSelected(offer) => {
                self.select_provider_offer(offer);
            }
            crate::view::train::Outcome::StartRemoteRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::TrainingStartRemote);
                if !self.settings.has_local_edits() && self.model.remote_start_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::TrainingStartRemote,
                        |correlation| {
                            crate::generated::encode_training_StartRemote(
                                correlation,
                                crate::generated::ProviderStartIntent {},
                            )
                        },
                    );
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::TrainingStartRemote,
                        UiError::busy("Remote start is unavailable."),
                    );
                }
            }
            crate::view::train::Outcome::StopRemoteRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::TrainingStopRemote);
                if self.model.remote_stop_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::TrainingStopRemote,
                        |correlation| {
                            crate::generated::encode_training_StopRemote(
                                correlation,
                                crate::generated::ProviderStopIntent {},
                            )
                        },
                    );
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::TrainingStopRemote,
                        UiError::busy("Remote stop is unavailable."),
                    );
                }
            }
            crate::view::train::Outcome::RetryReconciliationRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::TrainingRetryReconciliation);
                if self.model.remote_retry_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::TrainingRetryReconciliation,
                        crate::generated::encode_training_RetryReconciliation,
                    );
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::TrainingRetryReconciliation,
                        UiError::busy("Remote reconciliation is unavailable."),
                    );
                }
            }
        }
        Task::none()
    }

    pub(super) fn select_provider_offer(
        &mut self,
        identity: crate::generated::ProviderOfferIdentity,
    ) {
        self.model
            .begin_admission(ApplicationIntentEndpoint::TrainingSelect);
        if self.settings.has_local_edits() || !self.model.provider_select_available(&identity) {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::TrainingSelect,
                UiError::invalid("The selected provider offer is no longer available."),
            );
            return;
        }
        self.submit_intent(
            ApplicationIntentEndpoint::TrainingSelect,
            move |correlation| crate::generated::encode_training_Select(correlation, identity),
        );
    }

    pub(super) fn on_validate(&mut self, outcome: crate::view::validate::Outcome) -> Task<Message> {
        match outcome {
            crate::view::validate::Outcome::Sample(message) => {
                use crate::view::validate::samples::Message as Sample;
                match message {
                    Sample::Select(identity) => {
                        if self.model.validation_navigation_available()
                            && self.submit_intent(
                                ApplicationIntentEndpoint::ValidationSelectSample,
                                |correlation| {
                                    crate::generated::encode_validation_SelectSample(
                                        correlation,
                                        identity,
                                    )
                                },
                            )
                        {
                            self.abandon_viewer();
                            self.model.set_foreground_visual(Some(
                                crate::generated::PresentationSourceKind::Validation,
                            ));
                        }
                    }
                    Sample::Close => {
                        if self.model.validation_navigation_available()
                            && self.submit_intent(
                                ApplicationIntentEndpoint::ValidationCloseDetail,
                                crate::generated::encode_validation_CloseDetail,
                            )
                        {
                            self.abandon_viewer();
                            self.model.set_foreground_visual(Some(
                                crate::generated::PresentationSourceKind::Validation,
                            ));
                        }
                    }
                    Sample::Overlays(overlays) => {
                        self.submit_intent(
                            ApplicationIntentEndpoint::ValidationSetOverlays,
                            |correlation| {
                                crate::generated::encode_validation_SetOverlays(
                                    correlation,
                                    overlays,
                                )
                            },
                        );
                    }
                    Sample::Upscale(kernel) => {
                        if self.model.select_viewer_upscale(kernel) {
                            self.dispatch_viewer_desired();
                        }
                    }
                    Sample::OpenAnnotation => {
                        if self.copy_viewer_to_annotation() {
                            return self.transition_page(FeatureId::Annotate);
                        }
                    }
                    Sample::Atlas(_) | Sample::Fit | Sample::Original(_) | Sample::Labels(..) => {}
                }
            }
            crate::view::validate::Outcome::StartRequested => {
                self.request_start(FeatureId::Validate);
            }
            crate::view::validate::Outcome::StopRequested => {
                if self.guard_compute_stop(
                    FeatureId::Validate,
                    ApplicationIntentEndpoint::ValidationStop,
                ) {
                    self.submit_intent(
                        ApplicationIntentEndpoint::ValidationStop,
                        crate::generated::encode_validation_Stop,
                    );
                }
            }
            crate::view::validate::Outcome::Model(outcome) => {
                return self.on_model(FeatureId::Validate, outcome);
            }
            crate::view::validate::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::validate::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    fn on_product_action(
        &mut self,
        action: crate::view::image_viewer::ProductAction,
    ) -> Task<Message> {
        match action {
            crate::view::image_viewer::ProductAction::Annotate => {
                if self.copy_viewer_to_annotation() {
                    return self.transition_page(FeatureId::Annotate);
                }
            }
            crate::view::image_viewer::ProductAction::Upscale(kernel) => {
                if self.model.select_viewer_upscale(kernel) {
                    self.dispatch_viewer_desired();
                }
            }
        }
        Task::none()
    }
    pub(super) fn on_predict(&mut self, outcome: crate::view::predict::Outcome) -> Task<Message> {
        match outcome {
            crate::view::predict::Outcome::Product(action) => {
                return self.on_product_action(action);
            }
            crate::view::predict::Outcome::Inspect(path) => {
                self.submit_intent(ApplicationIntentEndpoint::PredictInspect, |correlation| {
                    crate::generated::encode_predict_Inspect(
                        correlation,
                        crate::generated::PredictionSourceQuery { path },
                    )
                });
            }
            crate::view::predict::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::predict::Outcome::StartRequested => {
                self.request_start(FeatureId::Predict);
            }
            crate::view::predict::Outcome::StopRequested => {
                if self
                    .guard_compute_stop(FeatureId::Predict, ApplicationIntentEndpoint::PredictStop)
                {
                    self.submit_intent(ApplicationIntentEndpoint::PredictStop, |correlation| {
                        crate::generated::encode_predict_Stop(
                            correlation,
                            crate::generated::PredictWorkflowIntent {
                                preview: crate::generated::default_request_predictStartpreview()
                                    .unwrap(),
                                saving: crate::generated::default_request_predictStartsaving()
                                    .unwrap(),
                                compiledpopulation: 0,
                            },
                        )
                    });
                }
            }
            crate::view::predict::Outcome::PauseRequested(paused) => {
                if self.model.predict_pause_available() {
                    self.submit_intent(ApplicationIntentEndpoint::PredictPause, |correlation| {
                        crate::generated::encode_predict_Pause(
                            correlation,
                            crate::generated::PredictPauseIntent { paused },
                        )
                    });
                }
            }
            crate::view::predict::Outcome::Model(outcome) => {
                return self.on_model(FeatureId::Predict, outcome);
            }
            crate::view::predict::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    pub(super) fn leave_live_workspace(&mut self) {
        self.cancel_live_crop();
        if self
            .workspace
            .live_editor()
            .finish_editor_input(&self.model)
            .is_some()
        {
            self.drain_live_policy();
        }
    }

    fn cancel_live_crop(&mut self) {
        if self.model.live_cancel_available() {
            self.submit_intent(
                ApplicationIntentEndpoint::LiveCancelCropEdit,
                crate::generated::encode_live_CancelCropEdit,
            );
        }
    }

    pub(super) fn refresh_live_devices(&mut self) {
        if self.workspace.active() == FeatureId::Live
            && self.workspace.live_source() == crate::generated::LiveSource::VideoDevice
            && !self
                .model
                .has_pending(ApplicationIntentEndpoint::LiveRefreshVideoDevices)
        {
            self.submit_intent(
                ApplicationIntentEndpoint::LiveRefreshVideoDevices,
                crate::generated::encode_live_RefreshVideoDevices,
            );
        }
    }

    pub(super) fn drain_live_preview(&mut self) {
        if self.workspace.active() != crate::generated::FeatureId::Live {
            return;
        }
        if let Some(request) = self.workspace.live_editor().next_preview(&self.model)
            && !self.submit_intent(ApplicationIntentEndpoint::LivePreviewAssist, move |id| {
                crate::generated::encode_live_PreviewAssist(id, request)
            })
        {
            self.workspace.live_editor().preview_reply(false);
        }
    }

    pub(super) fn drain_live_policy(&mut self) {
        let Some(edit) = self.workspace.live_editor().next_policy(&self.model) else {
            return;
        };
        let mut correlation = 0;
        let submitted = self.submit_intent(ApplicationIntentEndpoint::LiveEditPolicy, |id| {
            correlation = id;
            crate::generated::encode_live_EditPolicy(id, edit)
        });
        self.workspace
            .live_editor()
            .policy_sent(submitted.then_some(correlation));
    }

    pub(super) fn on_live(&mut self, outcome: crate::view::live::Outcome) -> Task<Message> {
        use crate::generated::*;
        use crate::view::live::Command;
        match outcome {
            crate::view::live::Outcome::Profile(request) => {
                if !self.submit_intent(ApplicationIntentEndpoint::SettingsLiveProfile, move |id| {
                    encode_settings_LiveProfile(id, request)
                }) {
                    self.workspace.live_editor().profile_reply(false);
                }
            }
            crate::view::live::Outcome::SourceEdited(schedule) => {
                if self.workspace.live_source() == LiveSource::VideoDevice {
                    self.refresh_live_devices();
                }
                return self.handle_settings_schedule(schedule);
            }
            crate::view::live::Outcome::PolicyQueued => {
                self.drain_live_policy();
                self.drain_live_preview();
            }
            crate::view::live::Outcome::PreviewQueued => self.drain_live_preview(),
            crate::view::live::Outcome::Dialog(id) => {
                self.open_dialog(id);
            }
            crate::view::live::Outcome::Command(command) => {
                match command {
                    Command::StartCollection => self.submit_intent(
                        ApplicationIntentEndpoint::LiveStartCollection,
                        encode_live_StartCollection,
                    ),
                    Command::StopCollection => self.submit_intent(
                        ApplicationIntentEndpoint::LiveStopCollection,
                        encode_live_StopCollection,
                    ),
                    Command::Hold(frame) => self
                        .submit_intent(ApplicationIntentEndpoint::LiveHold, move |id| {
                            encode_live_Hold(id, LiveHoldRequest { frame })
                        }),
                    Command::Resume => self
                        .submit_intent(ApplicationIntentEndpoint::LiveResume, encode_live_Resume),
                    Command::Keep(frame) => self
                        .submit_intent(ApplicationIntentEndpoint::LiveKeep, move |id| {
                            encode_live_Keep(id, frame)
                        }),
                    Command::AssistClick(click) => {
                        let mut correlation = 0;
                        let ok =
                            self.submit_intent(ApplicationIntentEndpoint::LiveAssistClick, |id| {
                                correlation = id;
                                encode_live_AssistClick(id, click.clone())
                            });
                        if ok {
                            self.workspace.live_editor().admit_click(correlation, click);
                        }
                        ok
                    }
                };
            }

            crate::view::live::Outcome::Refine(frame) => {
                if self
                    .submit_annotation_review(crate::view::annotation::ReviewAction::Refine(frame))
                {
                    return self.transition_page(FeatureId::Annotate);
                }
            }
            crate::view::live::Outcome::RefreshDevices => self.refresh_live_devices(),
            crate::view::live::Outcome::Product(action) => {
                if self.workspace.active() == FeatureId::Live {
                    return self.on_product_action(action);
                }
            }
            crate::view::live::Outcome::Model(outcome) => {
                return self.on_model(FeatureId::Live, outcome);
            }
            crate::view::live::Outcome::StartRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::LiveStart);
                let source = self.workspace.live_source();
                if self.settings.has_local_edits() || !self.model.live_start_available(source) {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::LiveStart,
                        UiError::busy("Live is unavailable or already changing state."),
                    );
                    return Task::none();
                }
                let extent = crate::generated::default_request_liveStartextent()
                    .expect("generated capture request extent");
                let Some(ratecap) = self
                    .settings
                    .draft()
                    .map(|draft| draft.workflows.live.ratecap.clone())
                else {
                    return Task::none();
                };
                let started =
                    self.submit_intent(ApplicationIntentEndpoint::LiveStart, move |correlation| {
                        crate::generated::encode_live_Start(
                            correlation,
                            LiveStart {
                                source,
                                extent,
                                ratecap,
                            },
                        )
                    });
                if started {
                    self.reconcile_presentation(false);
                }
            }
            crate::view::live::Outcome::BeginCrop => {
                if self
                    .model
                    .live_crop_available(crate::generated::LiveCaptureMode::Processing)
                    && self.submit_intent(
                        ApplicationIntentEndpoint::LiveBeginCropEdit,
                        crate::generated::encode_live_BeginCropEdit,
                    )
                {
                    self.reconcile_presentation(false);
                }
            }
            crate::view::live::Outcome::Apply(crop) => {
                if self
                    .model
                    .live_crop_available(crate::generated::LiveCaptureMode::Editing)
                    && self.model.live_preview_matches()
                    && self
                        .model
                        .live_snapshot
                        .as_ref()
                        .is_some_and(|state| state.capture.identity == crop.identity)
                {
                    self.submit_intent(
                        ApplicationIntentEndpoint::LiveApplyCrop,
                        move |correlation| {
                            crate::generated::encode_live_ApplyCrop(correlation, crop)
                        },
                    );
                }
            }
            crate::view::live::Outcome::CancelCrop => self.cancel_live_crop(),
            crate::view::live::Outcome::UndoCrop => {
                if self.model.live_undo_available() {
                    let identity = self
                        .model
                        .live_snapshot
                        .as_ref()
                        .unwrap()
                        .capture
                        .identity
                        .clone();
                    self.submit_intent(
                        ApplicationIntentEndpoint::LiveUndoCrop,
                        move |correlation| {
                            crate::generated::encode_live_UndoCrop(correlation, identity)
                        },
                    );
                }
            }
            crate::view::live::Outcome::StopRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::LiveStop);
                if self.model.live_stop_available() {
                    self.submit_intent(
                        ApplicationIntentEndpoint::LiveStop,
                        crate::generated::encode_live_Stop,
                    );
                } else {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::LiveStop,
                        UiError::busy("Live is inactive or already changing state."),
                    );
                }
            }
            crate::view::live::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    pub(super) fn on_export(&mut self, outcome: crate::view::export::Outcome) -> Task<Message> {
        match outcome {
            crate::view::export::Outcome::StartRequested => {
                if self.guard_compute_start(
                    FeatureId::Export,
                    ApplicationIntentEndpoint::ExportSystemStart,
                ) {
                    self.submit_intent(
                        ApplicationIntentEndpoint::ExportSystemStart,
                        |correlation| {
                            crate::generated::encode_exportsystem_Start(
                                correlation,
                                crate::generated::ExportWorkflowIntent {},
                            )
                        },
                    );
                }
            }
            crate::view::export::Outcome::StopRequested => {
                if self.guard_compute_stop(
                    FeatureId::Export,
                    ApplicationIntentEndpoint::ExportSystemStop,
                ) {
                    self.submit_intent(
                        ApplicationIntentEndpoint::ExportSystemStop,
                        crate::generated::encode_exportsystem_Stop,
                    );
                }
            }
            crate::view::export::Outcome::Model(outcome) => {
                return self.on_model(FeatureId::Export, outcome);
            }
            crate::view::export::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::export::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{LiveStart, SettingsApplicationProjection};
    use crate::transport_connection::{Capture, CapturedRecord};
    use crate::view_model::test_support::{accepted_model_for, bootstrapped};

    fn start_app() -> (App, Capture) {
        let (mut app, task) = crate::app::boot();
        drop(task);
        app.model = bootstrapped();
        app.workspace.select(FeatureId::Train);
        app.settings
            .install(app.model.settings_snapshot.as_ref().unwrap());
        let (connection, capture) = Connection::test_channel();
        app.connection = Some(connection);
        (app, capture)
    }

    fn next_intent(capture: &mut Capture, expected: ApplicationIntentEndpoint) -> Intent {
        let CapturedRecord::Intent(intent) = capture.try_recv().expect("submitted intent") else {
            panic!("expected intent");
        };
        assert_eq!(
            crate::generated::decode_application_intent_endpoint(intent.endpoint_id),
            Some(expected)
        );
        intent
    }

    fn settle_output_dialog(app: &mut App, correlation: u64, path: Option<&str>) {
        use crate::generated::{ApplicationEvent, ApplicationReply, FileDialogCompleted};
        use crate::view_model::test_support::{dialog_completion, settings_dialog_admission};

        let id = crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id;
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.stable_field_id == id)
            .unwrap();
        let active = settings_dialog_admission(fact, 1, 1);
        let terminal = dialog_completion(active.target.clone(), active.generation, 4, path);
        app.model
            .reduce_reply(correlation, Ok(ApplicationReply::FileDialogOpen(active)));
        assert!(
            app.model
                .file_dialog
                .as_ref()
                .unwrap()
                .page
                .as_ref()
                .unwrap()
                .loading
        );
        app.model
            .reduce_event(ApplicationEvent::FileDialogFileDialogCompleted(
                FileDialogCompleted { snapshot: terminal },
            ));
    }

    fn advance_inspection(
        app: &mut App,
        capture: &mut Capture,
    ) -> (Intent, crate::generated::TrainingCheckpointInspection) {
        app.advance_start();
        let inspection = next_intent(
            capture,
            ApplicationIntentEndpoint::TrainingInspectCheckpoint,
        );
        let fact = app
            .model
            .workflow
            .training
            .as_ref()
            .unwrap()
            .inspection
            .clone();
        (inspection, fact)
    }

    #[test]
    fn custom_file_results_apply_once_without_another_user_action() {
        use crate::application_codec::IntoApplicationValue;
        use crate::view_model::test_support::selected_model_dialog;
        for workflow in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            for event_first in [false, true] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(workflow);
                let path = "/tmp/custom.pt";
                let dialog =
                    selected_model_dialog(app.settings.draft().unwrap(), workflow, path, 1);
                app.open_model_dialog(dialog.target.clone());
                let opened = next_intent(&mut capture, ApplicationIntentEndpoint::FileDialogOpen);
                let reply = TransportEvent::IntentReply(IntentReply {
                    correlation: opened.correlation,
                    result: Ok(dialog.clone().into_application_transport_value()),
                });
                let event = TransportEvent::SystemEvent(SystemEvent {
                    state_revision: 0,
                    delivery: crate::generated::EventDelivery::Critical,
                    event: crate::generated::ApplicationEvent::FileDialogFileDialogCompleted(
                        crate::generated::FileDialogCompleted { snapshot: dialog },
                    ),
                });
                let (first, duplicate) = if event_first {
                    (event, reply)
                } else {
                    (reply, event)
                };
                drop(app.on_transport(first));
                let selected = crate::view_model::model_settings_projection(
                    app.settings.draft().unwrap(),
                    workflow,
                )
                .unwrap();
                assert_eq!(
                    selected.selection.key.source,
                    crate::generated::ModelSelectionSource::Custom
                );
                assert_eq!(selected.selection.artifact, path);
                next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
                assert!(app.model.workflow.pending_start.is_none());
                assert!(capture.try_recv().is_err());
                drop(app.on_transport(duplicate));
                assert_eq!(app.settings.state().queued_len(), 0);
                assert!(capture.try_recv().is_err());
                assert!(app.model.notices.is_empty());
            }
        }
    }

    #[test]
    fn cancelled_custom_file_results_preserve_the_selection() {
        use crate::application_codec::IntoApplicationValue;
        use crate::view_model::test_support::selected_model_dialog;
        let (mut app, mut capture) = start_app();
        let before = app.settings.draft().cloned();
        let mut dialog = selected_model_dialog(
            app.settings.draft().unwrap(),
            FeatureId::Train,
            "/tmp/custom.pt",
            1,
        );
        dialog.selection.as_mut().unwrap().result =
            crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::FileDialogCancelled(
                crate::generated::FileDialogCancelled {},
            );
        app.open_model_dialog(dialog.target.clone());
        let opened = next_intent(&mut capture, ApplicationIntentEndpoint::FileDialogOpen);
        drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
            correlation: opened.correlation,
            result: Ok(dialog.into_application_transport_value()),
        })));
        assert_eq!(app.settings.draft(), before.as_ref());
        assert!(capture.try_recv().is_err());
        assert!(!app.model.workflow.train_continuation.refresh_requested);
    }

    fn validation_viewer() -> (App, Capture, crate::generated::UpscaleRequest) {
        use crate::generated::{PresentationSourceKind, UpscaleKernel};
        let (mut app, capture) = start_app();
        app.workspace.select(FeatureId::Validate);
        let metadata = crate::view_model::test_support::validation_image_metadata();
        let request = crate::generated::UpscaleRequest {
            source: metadata.frame,
            document: metadata.document,
            kernel: UpscaleKernel::Default,
        };
        app.model.requested_upscale = Some(request.clone());
        app.model.sent_upscale = Some(request.clone());
        app.model
            .set_foreground_visual(Some(PresentationSourceKind::Upscale));
        (app, capture, request)
    }

    fn validation_navigation() -> [crate::view::validate::samples::Message; 2] {
        use crate::view::validate::samples::Message as Sample;
        [
            Sample::Select(crate::generated::ValidationSampleIdentity {
                generation: 7,
                datasetindex: 42,
            }),
            Sample::Close,
        ]
    }

    fn assert_validation_viewer_retained(app: &App, request: &crate::generated::UpscaleRequest) {
        assert_eq!(app.model.requested_upscale.as_ref(), Some(request));
        assert_eq!(app.model.sent_upscale.as_ref(), Some(request));
        assert_eq!(
            app.model.foreground_visual(),
            Some(crate::generated::PresentationSourceKind::Upscale)
        );
        assert!(!app.presentation.stop_requested);
    }

    #[test]
    fn compute_primary_stop_routes_to_each_native_owner_once() {
        for (page, endpoint) in [
            (FeatureId::Train, ApplicationIntentEndpoint::TrainingStop),
            (
                FeatureId::Validate,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            (FeatureId::Predict, ApplicationIntentEndpoint::PredictStop),
            (
                FeatureId::Export,
                ApplicationIntentEndpoint::ExportSystemStop,
            ),
        ] {
            let (mut app, mut capture) = start_app();
            let training = app.model.workflow.training.as_mut().unwrap();
            training.activity = crate::generated::TrainingActivity::Local;
            training.local.active = true;
            training.local.terminal.outcome = crate::generated::ComputeOperationOutcome::Running;
            for operation in [
                &mut app.model.workflow.validation.as_mut().unwrap().operation,
                &mut app.model.predict_snapshot.as_mut().unwrap().operation,
                app.model.workflow.export.as_mut().unwrap(),
            ] {
                operation.active = true;
                operation.terminal.outcome = crate::generated::ComputeOperationOutcome::Running;
            }
            let stop = |app: &mut App| match page {
                FeatureId::Train => {
                    app.on_train(crate::view::train::Outcome::TrainingStopRequested)
                }
                FeatureId::Validate => {
                    app.on_validate(crate::view::validate::Outcome::StopRequested)
                }
                FeatureId::Predict => app.on_predict(crate::view::predict::Outcome::StopRequested),
                FeatureId::Export => app.on_export(crate::view::export::Outcome::StopRequested),
                _ => unreachable!(),
            };
            drop(stop(&mut app));
            next_intent(&mut capture, endpoint);
            assert!(app.model.primary_action_active(page));
            drop(stop(&mut app));
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn live_source_choice_uses_native_capture_defaults_independently_of_window_size() {
        use crate::generated::{
            LiveSource, default_request_liveStartextent, default_request_liveStartratecap,
        };
        for source in crate::generated::LIVE_SOURCE_VALUES.iter().copied() {
            let (mut app, mut capture) = start_app();
            app.workspace.select(FeatureId::Live);
            let handled = |message| crate::view::router::Message::Live(message);
            app.model.window_width = 7680;
            app.model.window_height = 4320;
            let extent = default_request_liveStartextent().unwrap();
            drop(app.on_workspace(handled(crate::view::live::Message::Source(source))));
            if source == LiveSource::VideoDevice {
                let refresh = next_intent(
                    &mut capture,
                    ApplicationIntentEndpoint::LiveRefreshVideoDevices,
                );
                let result = crate::generated::LiveVideoDevicesChanged {
                    revision: 2,
                    refreshing: false,
                    inventory: crate::generated::VideoDeviceInventory {
                        devices: vec![crate::generated::VideoDeviceFact {
                            path: app
                                .settings
                                .draft()
                                .unwrap()
                                .workflows
                                .live
                                .videodevicepath
                                .clone(),
                            name: "Fixture camera".into(),
                            availability: crate::generated::VideoDeviceAvailability::Available,
                            link: crate::generated::VideoDeviceLink {
                                usbpath: String::new(),
                                speedmbps: None,
                            },
                        }],
                        error: String::new(),
                        truncated: false,
                    },
                };
                app.model.reduce_reply(
                    refresh.correlation,
                    Ok(crate::generated::ApplicationReply::LiveRefreshVideoDevices(
                        result,
                    )),
                );
            }
            let updated = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
            let mut saved = app.model.settings_snapshot.clone().unwrap();
            saved.revision += 1;
            saved.settingsstate = app.settings.draft().unwrap().clone();
            app.model.reduce_reply(
                updated.correlation,
                Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
            );
            app.settle_settings_reply(Some(ApplicationIntentEndpoint::SettingsUpdate), true, false);
            drop(app.on_workspace(handled(crate::view::live::Message::StartRequested)));
            let intent = next_intent(&mut capture, ApplicationIntentEndpoint::LiveStart);
            assert_eq!(
                intent,
                crate::generated::encode_live_Start(
                    intent.correlation,
                    LiveStart {
                        source,
                        extent,
                        ratecap: default_request_liveStartratecap().unwrap(),
                    }
                )
                .record
            );
            assert!(app.model.live_stop_available());
            drop(app.on_workspace(handled(crate::view::live::Message::StopRequested)));
            next_intent(&mut capture, ApplicationIntentEndpoint::LiveStop);
            app.rebase_page(FeatureId::Train);
            assert!(
                !app.model
                    .has_pending(ApplicationIntentEndpoint::LiveCancelCropEdit)
            );
        }
    }

    fn receive_live_state(app: &mut App, state: &crate::generated::LiveSnapshot) {
        drop(app.on_transport(TransportEvent::SystemEvent(SystemEvent {
            state_revision: state.revision,
            delivery: crate::generated::EventDelivery::Critical,
            event: crate::generated::ApplicationEvent::LiveLiveChanged(
                crate::generated::LiveChanged {
                    snapshot: state.clone(),
                },
            ),
        })));
    }

    fn encode_live_draw(
        app: &mut App,
        surface: Surface,
        placement: crate::presentation_surface::Placement,
    ) -> impl Drop + use<> {
        let read = crate::presentation_surface::test_sample_read(surface.frame.unwrap());
        crate::presentation_surface::record_workspace_draw(surface, placement);
        drop(
            app.on_presentation(crate::app::presentation::Message::Surface(
                crate::presentation_surface::Notification::Drawn,
            )),
        );
        read
    }

    fn live_product(app: &mut App, action: crate::view::image_viewer::ProductAction) {
        drop(app.on_workspace(crate::view::router::Message::Live(
            crate::view::live::Message::Product(action),
        )));
    }

    fn assert_live_upscale(
        app: &mut App,
        capture: &mut Capture,
        source: VisualFrame,
        document: crate::generated::VisualDocumentFacts,
    ) {
        let kernel = crate::generated::UpscaleKernel::ShiftLut;
        let expected = crate::generated::UpscaleRequest {
            source,
            document,
            kernel,
        };
        assert!(app.model.upscale_start_available());
        assert_eq!(
            app.model.viewer_upscale_request(kernel).as_ref(),
            Some(&expected)
        );
        live_product(
            app,
            crate::view::image_viewer::ProductAction::Upscale(kernel),
        );
        let intent = next_intent(capture, ApplicationIntentEndpoint::UpscaleStart);
        assert_eq!(
            intent,
            crate::generated::encode_upscale_Start(intent.correlation, expected).record
        );
    }

    #[test]
    fn running_camera_receivers_handle_a_late_predict_draw_and_an_older_screen_product() {
        use crate::generated::{
            ApplicationSystem, LiveCaptureMode, LiveSource, PredictImageMetadata,
            PresentationSourceKind,
        };
        use crate::presentation_surface::{self as surface, Placement, metadata};
        use crate::view_model::test_support::{
            live_image, live_surface, product_surface, screen_editing, visual_frame,
        };

        for origin in [FeatureId::Predict, FeatureId::Live] {
            surface::reset_test_releases();
            let (mut app, mut capture) = start_app();
            app.rebase_page(origin);
            let mut state = screen_editing();
            state.capture.mode = LiveCaptureMode::Processing;
            let previous = if origin == FeatureId::Predict {
                let predict = app.model.predict_snapshot.as_mut().unwrap();
                predict.frame = visual_frame(PresentationSourceKind::Predict, 10);
                predict.contentidentity = 73;
                let image = PredictImageMetadata::from(&*predict);
                product_surface(
                    &image.frame,
                    metadata::encode_product(ApplicationSystem::Predict, image.clone()),
                    None,
                    1,
                )
            } else {
                let screen = live_image(&state, 11, false);
                state.frame = screen.frame.clone();
                receive_live_state(&mut app, &state);
                live_surface(&screen, 1)
            };
            app.present_native_frame(previous.frame.unwrap());
            let old_read = surface::test_sample_read(previous.frame.unwrap());
            app.rebase_page(FeatureId::Live);
            state.revision += 1;
            state.capture.source = LiveSource::VideoDevice;
            state.capture.identity.session += 1;
            state.frame = visual_frame(PresentationSourceKind::Live, 13);
            state.document.meaningidentity = 74;
            receive_live_state(&mut app, &state);

            // An admitted old encoder may still publish its draw after navigation.
            surface::record_workspace_draw(previous, Placement::Contain);
            drop(
                app.on_presentation(crate::app::presentation::Message::Surface(
                    surface::Notification::Drawn,
                )),
            );
            assert!(surface::viewer_annotation_request().is_some());
            assert!(
                app.model
                    .viewer_annotation_request(FeatureId::Live)
                    .is_none()
            );
            while capture.try_recv().is_ok() {} // Foreground selection.
            live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
            assert_eq!(app.workspace.active(), FeatureId::Live);
            assert!(capture.try_recv().is_err());
            assert!(!app.model.upscale_start_available());
            let camera = live_image(&state, 12, false);
            let current = live_surface(&camera, 2);
            app.present_native_frame(current.frame.unwrap());
            let _camera_read = encode_live_draw(&mut app, current, Placement::Contain);
            assert_live_upscale(
                &mut app,
                &mut capture,
                camera.frame.clone(),
                camera.document.clone(),
            );
            let expected = current.annotation_request(&camera.frame);
            live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
            let open = next_intent(&mut capture, ApplicationIntentEndpoint::AnnotationOpen);
            assert_eq!(
                open,
                crate::generated::encode_annotation_Open(open.correlation, expected).record
            );
            drop(old_read);
        }
        surface::reset_test_releases();
    }

    #[test]
    fn live_upscale_uses_the_drawable_input_and_annotation_uses_the_encoded_output() {
        use crate::generated::{
            AnnotationOpen, ApplicationSystem, LiveCaptureMode, PresentationSourceKind,
            UpscaleImageMetadata, VisualRegion,
        };
        use crate::presentation_surface::{self as surface, Placement, metadata};
        use crate::view_model::test_support::{
            live_image, live_surface, product_surface, screen_editing,
        };

        for derived in [false, true] {
            for replace_before_draw in [false, true] {
                surface::reset_test_releases();
                let (mut app, mut capture) = start_app();
                app.rebase_page(FeatureId::Live);
                let mut state = screen_editing();
                state.capture.mode = LiveCaptureMode::Processing;
                state.document.meaningidentity = 41;
                let input = live_image(&state, 17, false);
                state.frame = input.frame.clone();
                receive_live_state(&mut app, &state);
                let (displayed, mut display) = if derived {
                    let mut output = input.frame.clone();
                    output.source.kind = PresentationSourceKind::Upscale;
                    output.revision = 19;
                    output.extent = input
                        .frame
                        .extent
                        .checked_scale(UpscaleImageMetadata::OUTPUT_SCALE)
                        .unwrap();
                    output.content = input
                        .frame
                        .content
                        .checked_scale(UpscaleImageMetadata::OUTPUT_SCALE)
                        .unwrap();
                    let image = UpscaleImageMetadata {
                        frame: output.clone(),
                        input: input.frame.clone(),
                        preparedextent: input.frame.extent.clone(),
                        preparedcontent: input.frame.content.clone(),
                        scene: app.model.upscale_snapshot.as_ref().unwrap().scene.clone(),
                    };
                    let display = product_surface(
                        &output,
                        metadata::encode_product(ApplicationSystem::Upscale, image),
                        Some(metadata::encode_product(
                            ApplicationSystem::Live,
                            input.clone(),
                        )),
                        1,
                    );
                    (output, display)
                } else {
                    (input.frame.clone(), live_surface(&input, 1))
                };
                app.present_native_frame(display.frame.unwrap());
                display.crop = Some([3, 5, 173, 109]);
                let _display_read = encode_live_draw(&mut app, display, Placement::Contain);
                let _replacement_read;
                let current = if replace_before_draw {
                    state.document.meaningidentity += 1;
                    let replacement = live_image(&state, 21, false);
                    let next = live_surface(&replacement, 2);
                    app.present_native_frame(next.frame.unwrap());
                    _replacement_read = surface::test_sample_read(next.frame.unwrap());
                    state.revision += 1;
                    state.frame = replacement.frame.clone();
                    receive_live_state(&mut app, &state);
                    replacement
                } else {
                    input
                };
                let expected = AnnotationOpen {
                    source: displayed,
                    crop: VisualRegion {
                        x: 3,
                        y: 5,
                        width: 173,
                        height: 109,
                    },
                    target: VisualExtent {
                        width: 173,
                        height: 109,
                    },
                };
                assert_eq!(
                    app.model
                        .viewer_annotation_request(FeatureId::Live)
                        .as_ref(),
                    Some(&expected)
                );
                while capture.try_recv().is_ok() {} // Foreground selection.
                use crate::generated::{UPSCALE_KERNEL_VALUES, UpscaleKernel, UpscaleRequest};
                use crate::view::image_viewer::ProductAction;
                let original = app.model.requested_upscale.clone();
                app.model.connection = crate::view_model::ConnectionState::Reconnecting;
                live_product(&mut app, ProductAction::Upscale(UpscaleKernel::RealPlksr));
                assert_eq!(app.model.requested_upscale, original);
                assert!(capture.try_recv().is_err());
                app.model.connection = crate::view_model::ConnectionState::Connected;

                let cached = UpscaleRequest {
                    source: current.frame.clone(),
                    document: current.document.clone(),
                    kernel: UpscaleKernel::ShiftLut,
                };
                let snapshot = app.model.upscale_snapshot.as_mut().unwrap();
                snapshot.kernel = cached.kernel;
                snapshot.ready = true;
                snapshot.input = cached.source.clone();
                snapshot.frame = crate::view_model::test_support::visual_frame(
                    PresentationSourceKind::Upscale,
                    23,
                );
                let slot = UPSCALE_KERNEL_VALUES
                    .iter()
                    .position(|k| *k == cached.kernel)
                    .unwrap();
                snapshot.methods[slot].completed = Some(cached);
                snapshot.methods[slot].available = true;
                snapshot.methods[slot].frame = snapshot.frame.clone();
                assert_live_upscale(&mut app, &mut capture, current.frame, current.document);
                assert_eq!(
                    app.model.foreground_visual(),
                    Some(PresentationSourceKind::Upscale)
                );

                // A new method before the first reply retains its own desired input.
                live_product(&mut app, ProductAction::Upscale(UpscaleKernel::RealPlksr));
                let desired = app.model.requested_upscale.clone().unwrap();
                assert_eq!(desired.kernel, UpscaleKernel::RealPlksr);
                assert_eq!(
                    app.model.foreground_visual(),
                    Some(PresentationSourceKind::Live)
                );
                let drawable = app.presentation.surface();
                app.model.set_drawable_live(None);
                live_product(&mut app, ProductAction::Upscale(UpscaleKernel::Default));
                assert_eq!(app.model.requested_upscale.as_ref(), Some(&desired));
                app.model.set_drawable_live(drawable);
                live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
                let open = next_intent(&mut capture, ApplicationIntentEndpoint::AnnotationOpen);
                assert_eq!(
                    open,
                    crate::generated::encode_annotation_Open(open.correlation, expected).record
                );
                assert_eq!(app.workspace.active(), FeatureId::Annotate);
            }
        }
        surface::reset_test_releases();
    }

    #[test]
    fn leaving_live_finishes_the_pressed_region_after_its_preview_reply() {
        use crate::application_codec::IntoApplicationValue;
        use crate::generated::LiveClassEditOrLiveRegionEditOrLiveLayerEditOrLiveSeedEditOrLiveGainEditOrLivePolicyResetOrLiveCropRuleEditVariant as Mutation;
        use crate::generated::*;
        use crate::presentation_surface::{self as surface, Placement};
        use crate::view::live::{LiveTree, Message as LiveMessage, Panel};
        use crate::view_model::test_support::{live_image, live_surface, screen_editing};
        use iced::mouse::{Button, Event as Mouse};
        let route = crate::view::router::Message::Live;
        for rebase in [true, false] {
            surface::reset_test_releases();
            let (mut app, mut capture) = start_app();
            let mut state = screen_editing();
            state.capture.mode = LiveCaptureMode::Processing;
            let image = live_image(&state, 7, false);
            state.frame = image.frame.clone();
            let mut region = default_livepolicyregion().unwrap();
            region.id.value = 1;
            region.kind = LiveRuleKind::Background;
            region.binding = image.capture.spatial_binding();
            let sampled = &region.binding.sampled;
            region.area = VisualRegion {
                x: sampled.x + sampled.width / 2 - 30,
                y: sampled.y + sampled.height / 2 - 30,
                width: 60,
                height: 60,
            };
            let snapshot = app.model.settings_snapshot.as_mut().unwrap();
            snapshot.settingsstate.currentview = FeatureId::Live;
            snapshot
                .settingsstate
                .workflows
                .live
                .policy
                .regions
                .push(region);
            let mut live = snapshot.settingsstate.workflows.live.clone();
            app.settings.install(snapshot);
            app.rebase_page(FeatureId::Live);
            receive_live_state(&mut app, &state);
            drop(app.on_workspace(route(LiveMessage::Panel(Panel::Regions))));
            let pointer = |app: &App, tree: &mut LiveTree, event, offset| {
                let page = app.workspace.live().view(
                    &app.model,
                    app.settings.state(),
                    app.presentation.surface(),
                    1280.0,
                );
                tree.pointer(page, event, offset)
                    .expect("mapped Live pointer")
            };
            let mut tree = LiveTree::new();
            let first = live_surface(&image, 1);
            app.present_native_frame(first.frame.unwrap());
            let read = encode_live_draw(&mut app, first, Placement::Contain);
            while capture.try_recv().is_ok() {}
            let press = || Mouse::ButtonPressed(Button::Left);
            let motion = || Mouse::CursorMoved {
                position: iced::Point::ORIGIN,
            };
            let drag = |app: &mut App, tree: &mut LiveTree, start, moved| {
                let begin = pointer(app, tree, press(), start);
                drop(app.on_workspace(route(begin)));
                assert!(!app.workspace.live().edit_pending());
                let change = pointer(app, tree, motion(), moved);
                drop(app.on_workspace(route(change)));
            };
            let reply = |app: &mut App, intent: Intent| {
                drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
                    correlation: intent.correlation,
                    result: Ok(state.clone().into_application_transport_value()),
                })));
            };

            drag(&mut app, &mut tree, 0.0, 12.0);
            let first_preview =
                next_intent(&mut capture, ApplicationIntentEndpoint::LiveEditPolicy);
            let release = pointer(&app, &mut tree, Mouse::ButtonReleased(Button::Left), 18.0);
            drop(app.on_workspace(route(release)));
            let completed = app.workspace.live().displayed_policy(&live).clone();
            assert_ne!(completed.regions, live.policy.regions);
            reply(&mut app, first_preview);
            let commit = next_intent(&mut capture, ApplicationIntentEndpoint::LiveEditPolicy);
            let mut published = app.model.settings_snapshot.clone().unwrap();
            assert_eq!(
                commit,
                encode_live_EditPolicy(
                    commit.correlation,
                    LivePolicyEdit {
                        version: published.livepolicyversion,
                        delivery: LiveEditDelivery::Commit,
                        mutation: Mutation::LiveRegionEdit(LiveRegionEdit {
                            operation: LiveListOperation::Replace,
                            index: (completed.regions.len() - 1) as u16,
                            destination: 0,
                            value: completed.regions.last().cloned()
                        }),
                    }
                )
                .record
            );
            published.revision += 1;
            published.livepolicyversion += 1;
            published.settingsstate.workflows.live.policy = completed.clone();
            let version = published.livepolicyversion;
            let publication = TransportEvent::SystemEvent(SystemEvent {
                state_revision: published.revision,
                delivery: EventDelivery::Critical,
                event: ApplicationEvent::SettingsSettingsChanged(SettingsChanged {
                    snapshot: published,
                }),
            });
            if rebase {
                drop(app.on_transport(publication));
                reply(&mut app, commit);
            } else {
                reply(&mut app, commit);
                drop(app.on_transport(publication));
            }
            live = app
                .model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .workflows
                .live
                .clone();
            assert_eq!(live.policy, completed);
            assert!(!app.workspace.live().edit_pending());
            while capture.try_recv().is_ok() {}
            drag(&mut app, &mut tree, 4.0, 14.0);
            let preview = next_intent(&mut capture, ApplicationIntentEndpoint::LiveEditPolicy);
            let late_release = pointer(&app, &mut tree, Mouse::ButtonReleased(Button::Left), 18.0);
            assert_ne!(app.workspace.live().displayed_policy(&live), &live.policy);
            if rebase {
                app.rebase_page(FeatureId::Train);
            } else {
                drop(app.transition_page(FeatureId::Train));
            }
            assert_eq!(app.workspace.live().displayed_policy(&live), &live.policy);
            while capture.try_recv().is_ok() {}
            reply(&mut app, preview);
            assert_eq!(app.workspace.active(), FeatureId::Train);
            let cancel = next_intent(&mut capture, ApplicationIntentEndpoint::LiveEditPolicy);
            assert_eq!(
                cancel,
                encode_live_EditPolicy(
                    cancel.correlation,
                    LivePolicyEdit {
                        version,
                        delivery: LiveEditDelivery::Cancel,
                        mutation: Mutation::LivePolicyReset(LivePolicyReset {}),
                    }
                )
                .record
            );
            reply(&mut app, cancel);
            assert!(!app.workspace.live().edit_pending());
            drop(read);
            app.rebase_page(FeatureId::Live);
            let returned = live_surface(&image, 2);
            app.present_native_frame(returned.frame.unwrap());
            let returned_read = encode_live_draw(&mut app, returned, Placement::Contain);
            drop(app.on_workspace(route(late_release)));
            let mut returned_tree = LiveTree::new();
            drag(&mut app, &mut returned_tree, 4.0, 14.0);
            assert!(
                app.model
                    .has_pending(ApplicationIntentEndpoint::LiveEditPolicy)
            );
            let stale = pointer(
                &app,
                &mut returned_tree,
                Mouse::ButtonReleased(Button::Left),
                20.0,
            );
            let uncertain = app.workspace.live().displayed_policy(&live).clone();
            drop(returned_read);
            if !rebase {
                continue;
            }

            drop(app.on_transport(TransportEvent::Disconnected(
                "peer replaced while dragging".into(),
            )));
            let (connection, mut replacement) = Connection::test_channel_with_epoch(2);
            drop(app.on_transport(TransportEvent::Connected(connection)));
            let snapshots = crate::view_model::test_support::bootstrap_snapshots()
                .into_iter()
                .map(|mut snapshot| {
                    match &mut snapshot {
                        ApplicationSnapshot::Settings(settings) => {
                            settings.livepolicyversion = version;
                            settings.settingsstate.currentview = FeatureId::Live;
                            settings.settingsstate.workflows.live = live.clone();
                        }
                        ApplicationSnapshot::Live(s) => *s = state.clone(),
                        _ => {}
                    }
                    snapshot
                })
                .collect();
            drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
                schema_fingerprint: SCHEMA_FINGERPRINT,
                input_epoch: 2,
                snapshots,
            })));
            assert_eq!(app.workspace.active(), FeatureId::Live);
            assert_eq!(app.workspace.live().displayed_policy(&live), &uncertain);
            assert!(
                !app.model
                    .has_pending(ApplicationIntentEndpoint::LiveEditPolicy)
            );
            let same_capture = live_surface(&image, 3);
            app.present_native_frame(same_capture.frame.unwrap());
            let _read = encode_live_draw(&mut app, same_capture, Placement::Contain);
            while replacement.try_recv().is_ok() {}
            drop(app.on_workspace(route(LiveMessage::Policy(
                crate::view::live::classes::Edit::Cancel,
            ))));
            let recovery = next_intent(&mut replacement, ApplicationIntentEndpoint::LiveEditPolicy);
            reply(&mut app, recovery);
            drop(app.on_workspace(route(stale)));
            assert_eq!(app.workspace.live().displayed_policy(&live), &live.policy);
            assert!(!app.workspace.live().edit_pending());
        }
        surface::reset_test_releases();
    }

    #[test]
    fn live_stop_admits_during_pending_edits_and_keeps_their_correlations() {
        use crate::view::live::Outcome;
        for pending in [
            ApplicationIntentEndpoint::LiveEditPolicy,
            ApplicationIntentEndpoint::LivePreviewAssist,
            ApplicationIntentEndpoint::LiveAssistClick,
            ApplicationIntentEndpoint::LiveHold,
            ApplicationIntentEndpoint::LiveResume,
        ] {
            let (mut app, mut capture) = start_app();
            app.model.live_snapshot.as_mut().unwrap().running = true;
            let edit = app.model.begin_intent(pending).unwrap();
            assert!(app.model.live_stop_available());
            drop(app.on_live(Outcome::StopRequested));
            let stop = next_intent(&mut capture, ApplicationIntentEndpoint::LiveStop);
            assert!(stop.correlation > edit);
            assert_eq!(app.model.pending_intent(edit), Some(pending));
            assert!(!app.model.live_stop_available());
            assert!(
                app.model
                    .begin_intent(ApplicationIntentEndpoint::LiveStop)
                    .is_err()
            );
        }
    }

    #[test]
    fn live_settings_debounce_survives_replies_and_sends_the_last_edit_once() {
        use crate::view::settings::Message as SettingsMessage;
        use crate::view::{live, router};
        for reply_before_timer in [false, true] {
            let (mut app, mut capture) = start_app();
            app.workspace.select(FeatureId::Live);
            let edit = |app: &mut App, message| {
                drop(app.on_workspace(router::Message::Live(message)));
                let (generation, delay) = app.settings.state().debounce.pending().unwrap();
                assert_eq!(delay, 100);
                generation
            };
            edit(&mut app, live::Message::Confidence(0.2));
            let opacity = edit(&mut app, live::Message::MaskOpacity(0.6));
            assert!(capture.try_recv().is_err());
            drop(app.on_workspace(router::Message::Live(live::Message::MaskOpacityFinished)));
            assert!(app.settings.state().debounce.pending().is_none());
            drop(app.on_settings(SettingsMessage::DebounceElapsed(opacity)));
            let first = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
            let mut authoritative = app.settings.draft().unwrap().clone();
            let generations =
                [0.3, 0.4, 0.5].map(|value| edit(&mut app, live::Message::Confidence(value)));
            app.flush_settings_edits();
            drop(app.on_settings(SettingsMessage::DebounceElapsed(generations[0])));
            assert!(capture.try_recv().is_err());
            let settle = |app: &mut App| {
                let mut snapshot = app.model.settings_snapshot.clone().unwrap();
                snapshot.settingsstate = authoritative.clone();
                snapshot.revision += 1;
                app.model.reduce_reply(
                    first.correlation,
                    Ok(crate::generated::ApplicationReply::SettingsUpdate(snapshot)),
                );
                app.settle_settings_reply(
                    Some(ApplicationIntentEndpoint::SettingsUpdate),
                    true,
                    false,
                );
            };
            if reply_before_timer {
                settle(&mut app);
            }
            assert!(capture.try_recv().is_err());
            drop(app.on_settings(SettingsMessage::DebounceElapsed(generations[2])));
            assert!(app.settings.state().debounce.pending().is_none());
            if !reply_before_timer {
                assert!(capture.try_recv().is_err());
                settle(&mut app);
            }
            let last = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
            let update =
                crate::generated::edit_workflowslivedisplayconfidence(&mut authoritative, 0.5);
            let expected = crate::generated::encode_settings_Update(
                last.correlation,
                crate::generated::SettingsUpdateRequest {
                    updates: vec![update],
                    laneconfiguration: None,
                    trainingmodelcount: None,
                },
            );
            assert_eq!(last, expected.record);
            assert_eq!(
                app.settings
                    .draft()
                    .unwrap()
                    .workflows
                    .live
                    .display
                    .confidence,
                0.5
            );
            drop(app.on_settings(SettingsMessage::DebounceElapsed(generations[2])));
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn leaving_live_withdraws_selection_and_inflight_crop_commands() {
        use crate::application_codec::IntoApplicationValue;
        use crate::generated::{LiveCaptureMode, LiveCrop, PresentationSourceKind};
        use crate::view::live::{CropEdit, Message as LiveMessage};
        use crate::view_model::test_support::{live_image, live_surface, screen_editing};
        let route = crate::view::router::Message::Live;
        for pending in [
            ApplicationIntentEndpoint::LiveStart,
            ApplicationIntentEndpoint::LiveBeginCropEdit,
            ApplicationIntentEndpoint::LiveApplyCrop,
        ] {
            for rebase in [true, false] {
                crate::presentation_surface::reset_test_releases();
                let (mut app, mut capture) = start_app();
                app.rebase_page(FeatureId::Live);
                let mut state = screen_editing();
                let _read;
                let message = match pending {
                    ApplicationIntentEndpoint::LiveStart => {
                        state = app.model.live_snapshot.clone().unwrap();
                        LiveMessage::StartRequested
                    }
                    ApplicationIntentEndpoint::LiveBeginCropEdit => {
                        state.capture.mode = LiveCaptureMode::Processing;
                        state.frame = live_image(&state, 7, false).frame;
                        receive_live_state(&mut app, &state);
                        app.model.requested_upscale = Some(crate::generated::UpscaleRequest {
                            kernel: crate::generated::UpscaleKernel::Default,
                            source: state.frame.clone(),
                            document: state.document.clone(),
                        });
                        app.model
                            .set_foreground_visual(Some(PresentationSourceKind::Upscale));
                        LiveMessage::BeginCrop
                    }
                    ApplicationIntentEndpoint::LiveApplyCrop => {
                        let image = live_image(&state, 8, true);
                        state.frame = image.frame.clone();
                        receive_live_state(&mut app, &state);
                        let surface = live_surface(&image, 1);
                        app.present_native_frame(surface.frame.unwrap());
                        _read = encode_live_draw(
                            &mut app,
                            surface,
                            crate::presentation_surface::Placement::Fitted,
                        );
                        drop(app.on_workspace(route(LiveMessage::Crop(
                            state.capture.identity.clone(),
                            CropEdit::Reset,
                        ))));
                        LiveMessage::Crop(state.capture.identity.clone(), CropEdit::Apply)
                    }
                    _ => unreachable!(),
                };
                while capture.try_recv().is_ok() {} // Initial presentation selection.
                drop(app.on_workspace(route(message.clone())));
                let intent = next_intent(&mut capture, pending);
                if pending == ApplicationIntentEndpoint::LiveApplyCrop {
                    let crop = LiveCrop {
                        identity: state.capture.identity.clone(),
                        region: state.capture.defaultcrop.clone(),
                        regions: Vec::new(),
                    };
                    assert_eq!(
                        intent,
                        crate::generated::encode_live_ApplyCrop(intent.correlation, crop).record
                    );
                }
                if pending == ApplicationIntentEndpoint::LiveBeginCropEdit {
                    assert_eq!(
                        app.model.foreground_visual(),
                        Some(PresentationSourceKind::Live)
                    );
                    assert!(app.model.requested_upscale.is_none());
                }
                while capture.try_recv().is_ok() {} // Begin can retire the derived view.
                drop(app.on_workspace(route(message)));
                assert!(capture.try_recv().is_err());
                assert!(app.model.live_stop_available());
                if rebase {
                    app.rebase_page(FeatureId::Train);
                } else {
                    drop(app.transition_page(FeatureId::Train));
                }
                let cancel =
                    next_intent(&mut capture, ApplicationIntentEndpoint::LiveCancelCropEdit);
                while capture.try_recv().is_ok() {} // Local navigation persists the route.
                app.rebase_page(FeatureId::Live);
                drop(app.on_workspace(route(LiveMessage::StopRequested)));
                let stop = next_intent(&mut capture, ApplicationIntentEndpoint::LiveStop);
                assert!(
                    intent.correlation < cancel.correlation
                        && cancel.correlation < stop.correlation
                );

                // Replies may follow the newer terminal event. Each correlation
                // settles independently without resurrecting an earlier edit/run.
                state.running = true;
                state.revision += 1;
                state.croppending = pending != ApplicationIntentEndpoint::LiveStart;
                let initial = state.clone();
                state.revision += 1;
                state.croppending = true;
                let withdrawing = state.clone();
                state.revision += 1;
                state.cancellationrequested = true;
                let stopping = state.clone();
                state.revision += 1;
                state.running = false;
                state.cancellationrequested = false;
                state.croppending = false;
                receive_live_state(&mut app, &state);
                for (command, reply, endpoint) in [
                    (stop, stopping, ApplicationIntentEndpoint::LiveStop),
                    (
                        cancel,
                        withdrawing,
                        ApplicationIntentEndpoint::LiveCancelCropEdit,
                    ),
                    (intent, initial, pending),
                ] {
                    assert_eq!(
                        app.model.pending_intent(command.correlation),
                        Some(endpoint)
                    );
                    drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
                        correlation: command.correlation,
                        result: Ok(reply.into_application_transport_value()),
                    })));
                    assert_eq!(app.model.pending_intent(command.correlation), None);
                    assert_eq!(app.model.live_snapshot.as_ref(), Some(&state));
                }
                assert!(!app.model.primary_action_active(FeatureId::Live));
            }
        }
        crate::presentation_surface::reset_test_releases();
    }

    #[test]
    fn replacement_peer_bootstraps_a_fresh_live_draft_at_the_same_geometry() {
        use crate::generated::{ApplicationSnapshot, LiveCrop};
        use crate::view::live::{CropEdit, Message as LiveMessage};
        use crate::view_model::test_support::{live_image, live_surface, screen_editing};
        crate::presentation_surface::reset_test_releases();
        let (mut app, mut old_capture) = start_app();
        app.rebase_page(FeatureId::Live);
        let mut state = screen_editing();
        let preview = live_image(&state, 6, true);
        state.frame = preview.frame.clone();
        receive_live_state(&mut app, &state);
        let first_surface = live_surface(&preview, 1);
        app.present_native_frame(first_surface.frame.unwrap());
        let first_read = encode_live_draw(
            &mut app,
            first_surface,
            crate::presentation_surface::Placement::Fitted,
        );
        let identity = state.capture.identity.clone();
        let crop_message =
            |edit| crate::view::router::Message::Live(LiveMessage::Crop(identity.clone(), edit));
        while old_capture.try_recv().is_ok() {}
        drop(app.on_workspace(crop_message(CropEdit::Width("311".into()))));
        drop(app.on_workspace(crop_message(CropEdit::Apply)));
        let old = next_intent(&mut old_capture, ApplicationIntentEndpoint::LiveApplyCrop);
        let mut draft = state.capture.committed.clone();
        draft.width = 311;
        assert_eq!(
            old,
            crate::generated::encode_live_ApplyCrop(
                old.correlation,
                LiveCrop {
                    identity: identity.clone(),
                    region: draft,
                    regions: Vec::new(),
                }
            )
            .record
        );

        drop(app.on_transport(TransportEvent::Disconnected("peer replaced".into())));
        assert_eq!(app.model.pending_intent(old.correlation), None);
        assert!(!crate::presentation_surface::matches_drawn_preview(
            first_surface,
            &preview
        ));
        drop(first_read);
        let (outbound, _receiver) = futures_channel::mpsc::channel(8);
        let replacement = Connection::new(outbound);
        drop(app.on_transport(TransportEvent::Connected(replacement.clone())));
        let snapshots = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| match fact.value {
                ApplicationSnapshot::Live(_) => ApplicationSnapshot::Live(state.clone()),
                ApplicationSnapshot::Settings(mut settings) => {
                    settings.settingsstate.currentview = FeatureId::Live;
                    ApplicationSnapshot::Settings(settings)
                }
                other => other,
            })
            .collect();
        drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            input_epoch: 2,
            snapshots,
        })));
        assert_eq!(app.workspace.active(), FeatureId::Live);
        assert_eq!(app.model.pending_intent(old.correlation), None);

        let returned = live_surface(&preview, 2);
        app.present_native_frame(returned.frame.unwrap());
        drop(app.on_workspace(crop_message(CropEdit::Apply)));
        assert!(
            !app.model
                .has_pending(ApplicationIntentEndpoint::LiveApplyCrop)
        );
        let returned_read = encode_live_draw(
            &mut app,
            returned,
            crate::presentation_surface::Placement::Fitted,
        );
        replacement.flush(|| 4, |_| Ok(())).unwrap();
        drop(app.on_workspace(crop_message(CropEdit::Apply)));
        assert!(
            app.model
                .has_pending(ApplicationIntentEndpoint::LiveApplyCrop)
        );
        let mut sent = Vec::new();
        replacement.capture_output(&mut sent).unwrap();
        assert_eq!(sent.len(), 1);
        let envelope = crate::protocol::decode_envelope(&sent[0]).unwrap();
        let correlation = envelope
            .payload
            .field("correlation")
            .unwrap()
            .integer_u64()
            .unwrap();
        assert_ne!(correlation, old.correlation);
        let committed = LiveCrop {
            identity,
            region: state.capture.committed,
            regions: Vec::new(),
        };
        assert_eq!(
            sent[0],
            crate::generated::encode_live_ApplyCrop(correlation, committed)
                .record
                .encode()
                .unwrap()
        );
        drop(returned_read);
        crate::presentation_surface::reset_test_releases();
    }

    #[test]
    fn live_primary_routes_typed_start_and_stop_with_pending_reply_protection() {
        let (mut app, mut capture) = start_app();
        app.model.window_width = 64;
        app.model.window_height = 64;
        drop(app.on_live(crate::view::live::Outcome::StartRequested));
        let start = next_intent(&mut capture, ApplicationIntentEndpoint::LiveStart);
        assert!(app.model.primary_action_active(FeatureId::Live));
        assert!(app.model.live_stop_available());
        let mut running = app.model.live_snapshot.clone().unwrap();
        running.revision += 1;
        running.running = true;
        app.model.reduce_reply(
            start.correlation,
            Ok(crate::generated::ApplicationReply::LiveStart(
                running.clone(),
            )),
        );
        assert!(app.model.live_stop_available());
        drop(app.on_live(crate::view::live::Outcome::StopRequested));
        let stop = next_intent(&mut capture, ApplicationIntentEndpoint::LiveStop);
        assert!(app.model.primary_action_active(FeatureId::Live));
        assert!(!app.model.live_stop_available());
        drop(app.on_live(crate::view::live::Outcome::StopRequested));
        assert!(capture.try_recv().is_err());
        running.revision += 1;
        running.cancellationrequested = true;
        app.model.reduce_reply(
            stop.correlation,
            Ok(crate::generated::ApplicationReply::LiveStop(
                running.clone(),
            )),
        );
        assert!(app.model.primary_action_active(FeatureId::Live));
        assert!(!app.model.live_stop_available());
        running.revision += 1;
        running.running = false;
        running.cancellationrequested = false;
        app.model
            .reduce_event(crate::generated::ApplicationEvent::LiveLiveChanged(
                crate::generated::LiveChanged { snapshot: running },
            ));
        assert!(!app.model.primary_action_active(FeatureId::Live));
    }

    #[test]
    fn validation_navigation_refusal_preserves_the_viewer_without_busy_or_replay() {
        for message in validation_navigation() {
            for disconnected in [false, true] {
                let (mut app, mut capture, request) = validation_viewer();
                let pending = (!disconnected).then(|| {
                    app.model
                        .begin_intent(ApplicationIntentEndpoint::ValidationSetOverlays)
                        .unwrap()
                });
                if disconnected {
                    app.model.connection = crate::view_model::ConnectionState::Reconnecting;
                }
                for _ in 0..4 {
                    drop(app.on_validate(crate::view::validate::Outcome::Sample(message.clone())));
                }
                assert_validation_viewer_retained(&app, &request);
                assert!(app.model.notices.is_empty());
                assert!(capture.try_recv().is_err());
                if let Some(pending) = pending {
                    app.model.abandon_intent(pending);
                }
                app.model.connection = crate::view_model::ConnectionState::Connected;
                app.dispatch_viewer_desired();
                assert!(capture.try_recv().is_err());
            }
        }
    }

    #[test]
    fn validation_navigation_failed_submission_does_not_depart() {
        for message in validation_navigation() {
            let (mut app, mut capture, request) = validation_viewer();
            app.connection = None;
            drop(app.on_validate(crate::view::validate::Outcome::Sample(message)));
            assert_validation_viewer_retained(&app, &request);
            assert!(!app.model.notices.is_empty());
            assert!(app.model.validation_navigation_available());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn accepted_validation_navigation_submits_before_one_viewer_stop() {
        use crate::view::validate::samples::Message as Sample;
        for message in validation_navigation() {
            let (mut app, mut capture, _) = validation_viewer();
            drop(app.on_validate(crate::view::validate::Outcome::Sample(message.clone())));
            let endpoint = match &message {
                Sample::Select(_) => ApplicationIntentEndpoint::ValidationSelectSample,
                _ => ApplicationIntentEndpoint::ValidationCloseDetail,
            };
            let navigation = next_intent(&mut capture, endpoint);
            let expected = match &message {
                Sample::Select(identity) => crate::generated::encode_validation_SelectSample(
                    navigation.correlation,
                    identity.clone(),
                ),
                _ => crate::generated::encode_validation_CloseDetail(navigation.correlation),
            };
            assert_eq!(navigation, expected.record);
            next_intent(&mut capture, ApplicationIntentEndpoint::UpscaleStop);
            assert!(app.model.requested_upscale.is_none());
            assert!(app.model.sent_upscale.is_none());
            assert_eq!(
                app.model.foreground_visual(),
                Some(crate::generated::PresentationSourceKind::Validation)
            );
            assert!(!app.presentation.stop_requested);
            drop(app.on_validate(crate::view::validate::Outcome::Sample(message)));
            assert!(app.model.notices.is_empty());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn output_edits_only_schedule_settings_and_browse_only_opens_the_dialog() {
        use crate::view::train::{Outcome, output::Message as Output};
        let (mut app, mut capture) = start_app();
        drop(app.on_train(Outcome::Output(Output::Auto(false))));
        assert!(
            !app.settings
                .draft()
                .unwrap()
                .workflows
                .train
                .output
                .automatic
        );
        next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
        assert!(app.model.workflow.pending_start.is_none());

        let (mut app, mut capture) = start_app();
        let before = app
            .settings
            .draft()
            .unwrap()
            .workflows
            .train
            .output
            .directory
            .clone();
        let id = crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id;
        drop(app.on_train(Outcome::Output(Output::Browse(id))));
        let intent = next_intent(&mut capture, ApplicationIntentEndpoint::FileDialogOpen);
        settle_output_dialog(&mut app, intent.correlation, None);
        assert_eq!(
            app.settings
                .draft()
                .unwrap()
                .workflows
                .train
                .output
                .directory,
            before
        );
        assert!(app.model.notices.is_empty());
        assert!(
            app.model
                .file_dialog
                .as_ref()
                .is_some_and(|dialog| !dialog.active)
        );
        assert!(app.model.workflow.pending_start.is_none());
        assert!(app.model.workflow.output.run().is_none());
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn folder_selection_loads_history_without_starting_and_ignores_replaced_reply() {
        let (mut app, mut capture) = start_app();
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        settings.revision += 1;
        settings.settingsstate.workflows.train.output.automatic = true;
        settings.settingsstate.workflows.train.output.directory = "/saved/one".into();
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
        assert!(capture.try_recv().is_err());

        use crate::view::train::{Outcome, output::Message as Output};
        let id = crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id;
        drop(app.on_train(Outcome::Output(Output::Browse(id))));
        let dialog = next_intent(&mut capture, ApplicationIntentEndpoint::FileDialogOpen);
        settle_output_dialog(&mut app, dialog.correlation, Some("/saved/one"));
        app.advance_start();
        assert!(capture.try_recv().is_err());
        // The native settings owner settles the unchanged directory as a manual selection.
        settings.revision += 1;
        settings.settingsstate.workflows.train.output.automatic = false;
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
        let opened = next_intent(&mut capture, ApplicationIntentEndpoint::TrainingOpenRun);
        app.advance_start();
        assert!(capture.try_recv().is_err());
        assert!(app.model.workflow.pending_start.is_none());
        settings.revision += 1;
        settings.settingsstate.workflows.train.output.directory = "/saved/two".into();
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
        app.model.reduce_reply(
            opened.correlation,
            Ok(crate::generated::ApplicationReply::TrainingOpenRun(
                crate::generated::TrainingOpenedRun {
                    checkpointpath: None,
                    deployment: None,
                    selected: None,
                    generation: 1,
                    directory: "/saved/one".into(),
                    run: None,
                },
            )),
        );
        assert!(app.model.workflow.output.run().is_none());
        app.advance_start();
        next_intent(&mut capture, ApplicationIntentEndpoint::TrainingOpenRun);
        assert!(app.model.workflow.pending_start.is_none());
    }

    #[test]
    fn existing_output_selects_its_session_and_inspects_before_explicit_resume_start() {
        let (mut app, mut capture) = start_app();
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        settings.revision += 1;
        let train = &mut settings.settingsstate.workflows.train;
        train.output.automatic = false;
        train.output.directory = "/saved/run".into();
        train.request.fromscratch = true;
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
        let open = next_intent(&mut capture, ApplicationIntentEndpoint::TrainingOpenRun);
        app.model.reduce_reply(
            open.correlation,
            Ok(crate::generated::ApplicationReply::TrainingOpenRun(
                crate::generated::TrainingOpenedRun {
                    generation: 1,
                    directory: "/saved/run".into(),
                    run: None,
                    selected: None,
                    checkpointpath: Some("/saved/run/session.json".into()),
                    deployment: None,
                },
            )),
        );
        app.advance_start();
        let update = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
        let train = &app.settings.draft().unwrap().workflows.train;
        assert_eq!(train.request.weightspath, "/saved/run/session.json");
        assert!(!train.request.fromscratch);
        assert_eq!(
            train.modelsource,
            crate::generated::ModelSelectionSource::Custom
        );
        assert!(app.model.workflow.pending_start.is_none());
        let mut settled = settings;
        settled.revision += 1;
        settled.settingsstate = app.settings.draft().unwrap().clone();
        app.model.reduce_reply(
            update.correlation,
            Ok(crate::generated::ApplicationReply::SettingsUpdate(
                settled.clone(),
            )),
        );
        app.settings.settle_success(&settled);
        let (inspection, mut fact) = advance_inspection(&mut app, &mut capture);
        fact.generation += 1;
        fact.path = "/saved/run/session.json".into();
        fact.status = crate::generated::TrainingInspectionStatus::Ready;
        fact.checkpoint = Some(crate::generated::TrainingCheckpointCapability {
            path: fact.path.clone(),
            resumable: true,
            encoderpretraining: None,
            resumeerror: String::new(),
        });
        app.model.reduce_reply(
            inspection.correlation,
            Ok(crate::generated::ApplicationReply::TrainingInspectCheckpoint(fact)),
        );
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            crate::view_model::ContinuationMode::Resume
        );
        assert!(app.model.workflow.pending_start.is_none());
        app.request_start(FeatureId::Train);
        next_intent(
            &mut capture,
            ApplicationIntentEndpoint::TrainingPrepareResume,
        );
    }

    #[test]
    fn explicit_start_supersedes_open_and_intermediate_history_without_another_page() {
        for history in [false, true] {
            for resume in [false, true] {
                let (mut app, mut capture) = start_app();
                if resume {
                    select_resumable(&mut app);
                }
                let mut settings = app.model.settings_snapshot.clone().unwrap();
                settings.revision += 1;
                settings.settingsstate.workflows.train.output.automatic = false;
                settings.settingsstate.workflows.train.output.directory = "saved-output".into();
                app.model
                    .project_settings_snapshot(settings.clone())
                    .unwrap();
                app.settings.install(&settings);
                app.advance_start();
                let opened = next_intent(&mut capture, ApplicationIntentEndpoint::TrainingOpenRun);
                let pending =
                    if history {
                        app.model.reduce_reply(
                            opened.correlation,
                            Ok(crate::generated::ApplicationReply::TrainingOpenRun(
                                crate::view_model::test_support::saved_training_run(
                                    settings.settingsstate.workflows.train.request.clone(),
                                ),
                            )),
                        );
                        app.advance_start();
                        let first =
                            next_intent(&mut capture, ApplicationIntentEndpoint::TrainingHistory);
                        app.model.reduce_reply(
                            first.correlation,
                            Ok(crate::generated::ApplicationReply::TrainingHistory(
                                crate::generated::TrainingHistoryPage {
                                    generation: 3,
                                    nextcursor: 100,
                                    more: true,
                                    records: vec![],
                                },
                            )),
                        );
                        app.advance_start();
                        next_intent(&mut capture, ApplicationIntentEndpoint::TrainingHistory)
                    } else {
                        assert!(!app.model.compute_start_available(
                            app.settings.draft().unwrap(),
                            FeatureId::Train
                        ));
                        app.request_start(FeatureId::Train);
                        assert!(app.model.workflow.pending_start.is_none());
                        assert!(capture.try_recv().is_err());
                        continue;
                    };
                assert!(
                    app.model
                        .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
                );
                app.request_start(FeatureId::Train);
                assert!(app.model.workflow.output.saved().is_none());
                assert!(app.model.workflow.pending_start.is_some());
                assert!(capture.try_recv().is_err());
                let reply = if history {
                    crate::generated::ApplicationReply::TrainingHistory(
                        crate::generated::TrainingHistoryPage {
                            generation: 3,
                            nextcursor: 200,
                            more: true,
                            records: vec![],
                        },
                    )
                } else {
                    crate::generated::ApplicationReply::TrainingOpenRun(
                        crate::view_model::test_support::saved_training_run(
                            settings.settingsstate.workflows.train.request.clone(),
                        ),
                    )
                };
                app.model.reduce_reply(pending.correlation, Ok(reply));
                app.advance_start();
                next_intent(
                    &mut capture,
                    if resume {
                        ApplicationIntentEndpoint::TrainingPrepareResume
                    } else {
                        ApplicationIntentEndpoint::ModelSelect
                    },
                );
                assert!(app.model.workflow.output.saved().is_none());
                assert!(capture.try_recv().is_err());
            }
        }
    }

    #[test]
    fn custom_inspection_failures_block_start_without_automatic_retry() {
        for native_error in [false, true] {
            let (mut app, mut capture) = start_app();
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            snapshot.revision += 1;
            snapshot.settingsstate.workflows.train.modelsource =
                crate::generated::ModelSelectionSource::Custom;
            snapshot.settingsstate.workflows.train.request.weightspath = "/invalid.pt".into();
            app.model
                .project_settings_snapshot(snapshot.clone())
                .unwrap();
            app.settings.install(&snapshot);
            app.advance_start();
            let inspection = next_intent(
                &mut capture,
                ApplicationIntentEndpoint::TrainingInspectCheckpoint,
            );
            assert!(
                !app.model
                    .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            if native_error {
                let mut fact = app
                    .model
                    .workflow
                    .training
                    .as_ref()
                    .unwrap()
                    .inspection
                    .clone();
                fact.path = "/invalid.pt".into();
                fact.generation = 1;
                fact.status = crate::generated::TrainingInspectionStatus::Failed;
                fact.error = "corrupt checkpoint".into();
                app.model.reduce_reply(
                    inspection.correlation,
                    Ok(crate::generated::ApplicationReply::TrainingInspectCheckpoint(fact)),
                );
            } else {
                app.model.reduce_reply(
                    inspection.correlation,
                    Err(crate::protocol::ApplicationError {
                        category: crate::generated::ApplicationErrorCategory::Failed,
                        detail: "unavailable checkpoint".into(),
                    }),
                );
            }
            app.advance_start();
            assert!(matches!(
                app.model.workflow.train_continuation.capability,
                crate::view_model::CheckpointCapability::Failed
            ));
            assert!(
                !app.model
                    .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            app.request_start(FeatureId::Train);
            assert!(app.model.workflow.pending_start.is_none());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn deliberate_same_path_selection_refreshes_once_without_starting() {
        for failed in [false, true] {
            let (mut app, mut capture) = start_app();
            let checkpoint = select_resumable(&mut app);
            app.model.workflow.train_continuation.mode =
                crate::view_model::ContinuationMode::Transfer;
            app.model.workflow.train_continuation.mode_chosen = true;
            if failed {
                app.model.workflow.train_continuation.capability =
                    crate::view_model::CheckpointCapability::Failed;
            }
            // Ordinary updates preserve the chosen mode and do no archive work.
            let mut unrelated = app.model.settings_snapshot.clone().unwrap();
            unrelated.revision += 1;
            unrelated.settingsstate.ui.darkmode = !unrelated.settingsstate.ui.darkmode;
            app.model
                .project_settings_snapshot(unrelated.clone())
                .unwrap();
            app.settings.install(&unrelated);
            app.advance_start();
            assert_eq!(
                app.model.workflow.train_continuation.mode,
                crate::view_model::ContinuationMode::Transfer
            );
            assert!(capture.try_recv().is_err());
            drop(app.on_model(
                FeatureId::Train,
                crate::view::workflow::model_card::Outcome::ArtifactSelected(
                    EditSchedule::Debounce(1),
                ),
            ));
            let refresh = next_intent(
                &mut capture,
                ApplicationIntentEndpoint::TrainingInspectCheckpoint,
            );
            assert!(app.model.workflow.pending_start.is_none());
            app.advance_start();
            assert!(capture.try_recv().is_err());
            let mut ready = app
                .model
                .workflow
                .training
                .as_ref()
                .unwrap()
                .inspection
                .clone();
            ready.path = checkpoint.path.clone();
            ready.generation += 1;
            ready.status = crate::generated::TrainingInspectionStatus::Ready;
            ready.checkpoint = Some(checkpoint);
            app.model.reduce_reply(
                refresh.correlation,
                Ok(crate::generated::ApplicationReply::TrainingInspectCheckpoint(ready)),
            );
            app.advance_start();
            assert_eq!(
                app.model.workflow.train_continuation.mode,
                crate::view_model::ContinuationMode::Resume
            );
            assert!(app.model.workflow.pending_start.is_none());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn reconnect_recovers_compact_capability_without_inspecting_again() {
        for status in [
            crate::generated::TrainingInspectionStatus::Ready,
            crate::generated::TrainingInspectionStatus::Failed,
        ] {
            let (mut app, mut capture) = start_app();
            let checkpoint = select_resumable(&mut app);
            app.model.workflow.train_continuation = Default::default();
            let inspection = &mut app.model.workflow.training.as_mut().unwrap().inspection;
            inspection.generation = 7;
            inspection.path = checkpoint.path.clone();
            inspection.status = status;
            inspection.checkpoint = (status == crate::generated::TrainingInspectionStatus::Ready)
                .then_some(checkpoint.clone());
            inspection.error = "saved failure".into();
            app.advance_start();
            assert!(capture.try_recv().is_err());
            assert!(app.model.workflow.pending_start.is_none());
            if status == crate::generated::TrainingInspectionStatus::Ready {
                assert_eq!(
                    app.model.workflow.train_continuation.checkpoint(),
                    Some(&checkpoint)
                );
            } else {
                assert!(matches!(
                    app.model.workflow.train_continuation.capability,
                    crate::view_model::CheckpointCapability::Failed
                ));
            }
            app.model.workflow.train_continuation = Default::default();
            drop(app.on_model(
                FeatureId::Train,
                crate::view::workflow::model_card::Outcome::ArtifactSelected(
                    EditSchedule::Debounce(1),
                ),
            ));
            next_intent(
                &mut capture,
                ApplicationIntentEndpoint::TrainingInspectCheckpoint,
            );
            assert!(app.model.workflow.pending_start.is_none());
        }
    }

    #[test]
    fn selection_waits_for_cancelled_restore_and_validate_has_no_continuation_effect() {
        let (mut app, mut capture) = start_app();
        let checkpoint = select_resumable(&mut app);
        drop(app.on_model(
            FeatureId::Validate,
            crate::view::workflow::model_card::Outcome::ArtifactSelected(EditSchedule::Debounce(1)),
        ));
        assert!(!app.model.workflow.train_continuation.refresh_requested);
        assert_eq!(
            app.model.workflow.train_continuation.checkpoint(),
            Some(&checkpoint)
        );
        assert!(capture.try_recv().is_err());
        app.request_start(FeatureId::Train);
        let restore = next_intent(
            &mut capture,
            ApplicationIntentEndpoint::TrainingPrepareResume,
        );
        drop(app.on_model(
            FeatureId::Train,
            crate::view::workflow::model_card::Outcome::ArtifactSelected(EditSchedule::Debounce(1)),
        ));
        // CLEANUP-IGNORE: Same-path selection independently asserts cancellation before its distinct restore settlement.
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation
                .cancelled()
        );
        assert!(capture.try_recv().is_err());
        app.model.reduce_reply(
            restore.correlation,
            Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                checkpoint,
            )),
        );
        app.advance_start();
        next_intent(
            &mut capture,
            ApplicationIntentEndpoint::TrainingInspectCheckpoint,
        );
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn unrequested_resume_reply_never_creates_start() {
        let (mut app, mut capture) = start_app();
        use crate::generated::TrainingApplicationProjection;
        app.model.project_training_reply(
            71,
            crate::generated::ApplicationReply::TrainingPrepareResume(
                crate::generated::TrainingCheckpointCapability {
                    resumeerror: String::new(),
                    encoderpretraining: None,
                    path: "/saved/full.pt".into(),
                    resumable: true,
                },
            ),
        );
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
    }

    fn select_resumable(app: &mut App) -> crate::generated::TrainingCheckpointCapability {
        let mut snapshot = app.model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        let train = &mut snapshot.settingsstate.workflows.train;
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = "/saved/session.json".into();
        let checkpoint = crate::generated::TrainingCheckpointCapability {
            resumeerror: String::new(),
            encoderpretraining: None,
            path: train.request.weightspath.clone(),
            resumable: true,
        };
        app.model.workflow.train_continuation.select(train);
        app.model.workflow.train_continuation.capability =
            crate::view_model::CheckpointCapability::Ready(checkpoint.clone());
        app.model.workflow.train_continuation.mode = crate::view_model::ContinuationMode::Resume;
        app.model
            .project_settings_snapshot(snapshot.clone())
            .unwrap();
        app.settings.install(&snapshot);
        checkpoint
    }

    #[test]
    fn external_weights_settle_to_transfer_before_explicit_model_preparation() {
        let (mut app, mut capture) = start_app();
        let mut checkpoint = select_resumable(&mut app);
        checkpoint.resumable = false;
        app.model.workflow.train_continuation.capability =
            crate::view_model::CheckpointCapability::Idle;
        let (inspection, mut fact) = advance_inspection(&mut app, &mut capture);
        fact.path = checkpoint.path.clone();
        fact.generation = 1;
        fact.status = crate::generated::TrainingInspectionStatus::Running;
        app.model.reduce_reply(
            inspection.correlation,
            Ok(crate::generated::ApplicationReply::TrainingInspectCheckpoint(fact.clone())),
        );
        app.advance_start();
        assert!(
            !app.model
                .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
        );
        assert!(capture.try_recv().is_err());
        fact.status = crate::generated::TrainingInspectionStatus::Ready;
        fact.checkpoint = Some(checkpoint);
        app.model.reduce_event(
            crate::generated::ApplicationEvent::TrainingTrainingInspectionChanged(
                crate::generated::TrainingInspectionChanged { inspection: fact },
            ),
        );
        app.advance_start();
        assert!(
            app.model
                .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
        );
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            crate::view_model::ContinuationMode::Transfer
        );
        assert!(capture.try_recv().is_err());
        app.request_start(FeatureId::Train);
        next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .resume_checkpoint
                .is_none()
        );
    }

    #[test]
    fn explicit_resume_waits_for_restore_reply_and_settings_before_launch() {
        for (event_first, scratch_origin) in
            [(false, false), (true, false), (false, true), (true, true)]
        {
            let (mut app, mut capture) = start_app();
            let mut checkpoint = select_resumable(&mut app);
            if scratch_origin {
                // Deliberately synthetic historical lineage: Resume must retain
                // the native record without consulting today's source catalog.
                checkpoint.encoderpretraining =
                    Some(crate::generated::EncoderPretrainingProvenance {
                        assetid: "fixture/base-encoder".into(),
                        sourcerevision: "1".repeat(40),
                        sha256: "2".repeat(64),
                        adaptationrevision: 1,
                    });
                app.model.workflow.train_continuation.capability =
                    crate::view_model::CheckpointCapability::Ready(checkpoint.clone());
            }
            let lineage = checkpoint.encoderpretraining.clone();
            app.request_start(FeatureId::Train);
            let restore = next_intent(
                &mut capture,
                ApplicationIntentEndpoint::TrainingPrepareResume,
            );
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            snapshot.revision += 1;
            let train = &mut snapshot.settingsstate.workflows.train;
            train.request.resumepath = checkpoint.path.clone();
            train.usecompileddirectorydefaults = false;
            train.request.traincompiledpath = "/restored/train.bin".into();
            train.request.valcompiledpath = "/restored/val.bin".into();
            if event_first {
                app.model
                    .project_settings_snapshot(snapshot.clone())
                    .unwrap();
                app.settings.install(&snapshot);
                app.advance_start();
                assert!(capture.try_recv().is_err());
            }
            app.model.reduce_reply(
                restore.correlation,
                Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                    checkpoint,
                )),
            );
            if !event_first {
                app.advance_start();
                assert!(capture.try_recv().is_err());
                app.model
                    .project_settings_snapshot(snapshot.clone())
                    .unwrap();
                app.settings.install(&snapshot);
            }
            app.advance_start();
            next_intent(&mut capture, ApplicationIntentEndpoint::TrainingResume);
            assert!(
                !app.settings
                    .draft()
                    .unwrap()
                    .workflows
                    .train
                    .request
                    .fromscratch
            );
            assert_eq!(
                app.model
                    .workflow
                    .train_continuation
                    .checkpoint()
                    .unwrap()
                    .encoderpretraining,
                lineage
            );
            assert_eq!(
                app.model.workflow.train_continuation.mode,
                crate::view_model::ContinuationMode::Resume
            );
            assert!(app.model.workflow.pending_start.is_none());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn mode_change_cancels_unstarted_resume_even_when_restore_reply_arrives_late() {
        let (mut app, mut capture) = start_app();
        let checkpoint = select_resumable(&mut app);
        app.request_start(FeatureId::Train);
        let restore = next_intent(
            &mut capture,
            ApplicationIntentEndpoint::TrainingPrepareResume,
        );
        drop(app.on_train(crate::view::train::Outcome::Continuation(
            crate::view_model::ContinuationMode::Transfer,
        )));
        app.model.reduce_reply(
            restore.correlation,
            Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                checkpoint,
            )),
        );
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn start_prepares_once_and_waits_for_event_before_reply_to_settle() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let prepare = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        app.request_start(FeatureId::Train);
        assert!(capture.try_recv().is_err());
        let accepted =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        app.model
            .reduce_event(crate::generated::ApplicationEvent::ModelModelChanged(
                crate::generated::ModelChanged {
                    snapshot: accepted.clone(),
                },
            ));
        app.advance_start();
        assert!(capture.try_recv().is_err());
        app.model.reduce_reply(
            prepare.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
        );
        app.advance_start();
        next_intent(&mut capture, ApplicationIntentEndpoint::TrainingStart);
        app.advance_start();
        app.request_start(FeatureId::Train);
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn start_flushes_drafts_and_waits_for_settings_reply_after_its_event() {
        let (mut app, mut capture) = start_app();
        let schedule = app
            .settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowstrainrequesttraincompiledpath(
                    draft,
                    "/selected/train.bin".into(),
                )
            })
            .unwrap();
        drop(app.handle_settings_schedule(schedule));
        let EditSchedule::Debounce(generation) = schedule else {
            panic!("expected pending training edit");
        };
        assert_eq!(app.settings.state().debounce.pending(), Some((generation, 450)));
        let mut saved = app.model.settings_snapshot.clone().unwrap();
        saved.revision += 1;
        saved.settingsstate = app.settings.draft().unwrap().clone();
        app.request_start(FeatureId::Train);
        assert!(app.settings.state().debounce.pending().is_none());
        drop(app.on_settings(crate::view::settings::Message::DebounceElapsed(generation)));
        let settings = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
        app.model.settings_snapshot = Some(saved.clone());
        app.model.workflow.install_settings(&saved);
        app.advance_start();
        assert!(capture.try_recv().is_err());
        app.model.reduce_reply(
            settings.correlation,
            Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
        );
        app.settle_settings_reply(Some(ApplicationIntentEndpoint::SettingsUpdate), true, false);
        app.advance_start();
        next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn queued_execution_edits_settle_before_each_start_even_with_an_update_in_flight() {
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            for earlier_update in [false, true] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(feature);
                let mut first = None;
                if earlier_update {
                    let schedule = app
                        .settings
                        .state_mut()
                        .edit(EditCadence::Immediate, |draft| {
                            crate::generated::edit_uidarkmode(draft, true)
                        })
                        .unwrap();
                    drop(app.handle_settings_schedule(schedule));
                    let saved = app.settings.draft().unwrap().clone();
                    first = Some((
                        next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate),
                        saved,
                    ));
                }
                app.settings
                    .state_mut()
                    .edit(EditCadence::Debounced, |draft| match feature {
                        FeatureId::Train => {
                            crate::generated::edit_workflowstrainrequestlanes(draft, 3)
                        }
                        FeatureId::Validate => {
                            crate::generated::edit_workflowsvalidaterequestbatchsize(draft, 4)
                        }
                        FeatureId::Predict => {
                            crate::generated::edit_workflowspredictrequestlanes(draft, 3)
                        }
                        _ => unreachable!(),
                    })
                    .unwrap();
                let expected = app.settings.draft().unwrap().clone();
                app.request_start(feature);
                assert!(app.model.primary_action_active(feature));
                assert!(app.model.execution_edit_submission_available(feature));
                assert!(app.model.current_native_operation(feature).is_none());
                // Widget locking during preparation cannot lock submission of queued edits.
                app.settings.state_mut().execution_edit_locked = [true; 3];
                if let Some((intent, state)) = first {
                    assert!(capture.try_recv().is_err());
                    let mut saved = app.model.settings_snapshot.clone().unwrap();
                    saved.revision += 1;
                    saved.settingsstate = state;
                    app.model.project_settings_snapshot(saved.clone()).unwrap();
                    app.advance_start();
                    assert!(capture.try_recv().is_err());
                    app.model.reduce_reply(
                        intent.correlation,
                        Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
                    );
                    app.settle_settings_reply(
                        Some(ApplicationIntentEndpoint::SettingsUpdate),
                        true,
                        false,
                    );
                }
                let update = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
                let mut saved = app.model.settings_snapshot.clone().unwrap();
                saved.revision += 1;
                saved.settingsstate = expected;
                app.model.project_settings_snapshot(saved.clone()).unwrap();
                app.settings.install(&saved);
                app.advance_start();
                assert!(app.settings.state().update_in_flight());
                assert!(capture.try_recv().is_err());
                app.model.reduce_reply(
                    update.correlation,
                    Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
                );
                app.settle_settings_reply(
                    Some(ApplicationIntentEndpoint::SettingsUpdate),
                    true,
                    false,
                );
                app.advance_start();
                let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
                let accepted =
                    accepted_model_for(&app.model, app.settings.draft().unwrap(), feature);
                app.model.reduce_reply(
                    select.correlation,
                    Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
                );
                app.advance_start();
                let endpoint = match feature {
                    FeatureId::Train => ApplicationIntentEndpoint::TrainingStart,
                    FeatureId::Validate => ApplicationIntentEndpoint::ValidationStart,
                    FeatureId::Predict => ApplicationIntentEndpoint::PredictStart,
                    _ => unreachable!(),
                };
                next_intent(&mut capture, endpoint);
                assert!(!app.model.execution_edit_submission_available(feature));
                assert!(!app.settings.has_local_edits());
                assert!(capture.try_recv().is_err());
            }
        }
    }

    #[test]
    fn queued_training_preflight_resumes_submission_after_history_settlement() {
        for endpoint in [
            ApplicationIntentEndpoint::TrainingOpenRun,
            ApplicationIntentEndpoint::TrainingHistory,
        ] {
            let (mut app, mut capture) = start_app();
            let history = app.model.begin_intent(endpoint).unwrap();
            app.settings
                .state_mut()
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowstrainrequestlanes(draft, 3)
                })
                .unwrap();
            app.request_start(FeatureId::Train);
            assert!(app.model.primary_action_active(FeatureId::Train));
            assert!(capture.try_recv().is_err());
            assert!(!app.settings.state().update_in_flight());
            app.model.abandon_intent(history);
            app.advance_start();
            next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
            assert!(app.settings.state().update_in_flight());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn inspection_settlement_retries_requested_flushes_without_bypassing_debounce() {
        use crate::application_codec::IntoApplicationValue;
        for cadence in [EditCadence::Immediate, EditCadence::Debounced] {
            for failed in [false, true] {
                let (mut app, mut capture) = start_app();
                let mut authoritative = app.model.settings_snapshot.clone().unwrap();
                authoritative
                    .settingsstate
                    .workflows
                    .train
                    .request
                    .weightspath
                    .clear();
                app.settings.install(&authoritative);
                app.model.settings_snapshot = Some(authoritative);
                let correlation = app
                    .model
                    .begin_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint)
                    .unwrap();
                let schedule = app
                    .settings
                    .state_mut()
                    .edit(cadence, |draft| {
                        crate::generated::edit_workflowstrainrequestdeviceids(draft, vec![1])
                    })
                    .unwrap();
                drop(app.handle_settings_schedule(schedule));
                assert!(capture.try_recv().is_err());
                assert_eq!(
                    app.settings.state().has_deferred_flush(),
                    cadence == EditCadence::Immediate
                );
                let inspection = app
                    .model
                    .workflow
                    .training
                    .as_ref()
                    .unwrap()
                    .inspection
                    .clone();
                let reply = IntentReply {
                    correlation,
                    result: if failed {
                        Err(crate::protocol::ApplicationError {
                            category: crate::generated::ApplicationErrorCategory::Failed,
                            detail: "checkpoint inspection failed".into(),
                        })
                    } else {
                        Ok(inspection.into_application_transport_value())
                    },
                };
                drop(app.on_transport(TransportEvent::IntentReply(reply.clone())));
                if cadence == EditCadence::Immediate {
                    next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
                    assert!(app.settings.state().update_in_flight());
                    assert!(!app.settings.state().has_deferred_flush());
                } else {
                    assert!(!app.settings.state().update_in_flight());
                }
                assert!(capture.try_recv().is_err());
                drop(app.on_transport(TransportEvent::IntentReply(reply)));
                assert!(capture.try_recv().is_err());
                assert!(app.model.workflow.pending_start.is_none());
            }
        }
    }

    #[test]
    fn cancelled_or_disconnected_preflight_never_launches_after_settings_settle() {
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            for disconnect in [false, true] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(feature);
                app.settings
                    .state_mut()
                    .edit(EditCadence::Debounced, |draft| match feature {
                        FeatureId::Train => {
                            crate::generated::edit_workflowstrainrequestbatchsize(draft, 3)
                        }
                        FeatureId::Validate => {
                            crate::generated::edit_workflowsvalidaterequestlanes(draft, 3)
                        }
                        FeatureId::Predict => {
                            crate::generated::edit_workflowspredictrequestlanes(draft, 3)
                        }
                        _ => unreachable!(),
                    })
                    .unwrap();
                app.request_start(feature);
                let intent = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
                let mut saved = app.model.settings_snapshot.clone().unwrap();
                saved.revision += 1;
                saved.settingsstate = app.settings.draft().unwrap().clone();
                if disconnect {
                    drop(app.on_transport(TransportEvent::Disconnected("peer lost".into())));
                    assert!(!app.settings.has_local_edits());
                } else {
                    let stop = match feature {
                        FeatureId::Train => ApplicationIntentEndpoint::TrainingStop,
                        FeatureId::Validate => ApplicationIntentEndpoint::ValidationStop,
                        FeatureId::Predict => ApplicationIntentEndpoint::PredictStop,
                        _ => unreachable!(),
                    };
                    assert!(!app.guard_compute_stop(feature, stop));
                    app.model.reduce_reply(
                        intent.correlation,
                        Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
                    );
                    app.settle_settings_reply(
                        Some(ApplicationIntentEndpoint::SettingsUpdate),
                        true,
                        false,
                    );
                }
                app.advance_start();
                assert!(app.model.workflow.pending_start.is_none());
                assert!(capture.try_recv().is_err());
            }
        }
    }

    #[test]
    fn validation_start_submits_captured_preview_after_settings_and_model_settlement() {
        use crate::application_codec::FromApplicationValue;
        let (mut app, mut capture) = start_app();
        app.workspace.select(FeatureId::Validate);
        app.settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowsvalidatedisplayconfidencethreshold(draft, 0.437)
            })
            .unwrap();
        let expected = app.workspace.validation_preview(
            app.model.workflow.validation.as_ref(),
            app.settings
                .draft()
                .unwrap()
                .workflows
                .validate
                .display
                .clone(),
        );
        let mut saved = app.model.settings_snapshot.clone().unwrap();
        saved.revision += 1;
        saved.settingsstate = app.settings.draft().unwrap().clone();
        app.request_start(FeatureId::Validate);
        let update = next_intent(&mut capture, ApplicationIntentEndpoint::SettingsUpdate);
        // Local label interaction stays live while the accepted Start waits.
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::Samples(
                crate::view::validate::samples::Message::Labels(true, false),
            ),
        )));
        app.model.settings_snapshot = Some(saved.clone());
        app.model.workflow.install_settings(&saved);
        app.advance_start();
        assert!(capture.try_recv().is_err());
        app.model.reduce_reply(
            update.correlation,
            Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
        );
        app.settle_settings_reply(Some(ApplicationIntentEndpoint::SettingsUpdate), true, false);
        app.advance_start();
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        let active = active_preparation(&app, FeatureId::Validate);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(active)),
        );
        app.advance_start();
        assert!(capture.try_recv().is_err());
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::Samples(
                crate::view::validate::samples::Message::Labels(false, false),
            ),
        )));
        let accepted = accepted_model_for(
            &app.model,
            app.settings.draft().unwrap(),
            FeatureId::Validate,
        );
        model_event(&mut app, accepted);
        let start = next_intent(&mut capture, ApplicationIntentEndpoint::ValidationStart);
        let encoded = crate::generated::encode_validation_Start(
            start.correlation,
            crate::generated::ValidateWorkflowIntent {
                preview: expected.clone(),
            },
        );
        assert_eq!(start.fields, encoded.record.fields);
        let submitted = crate::generated::ValidationRunPreview::from_application_value(
            start.fields[0].value.clone(),
        )
        .unwrap();
        assert_eq!(submitted, expected);
        assert!(submitted.groundtruthlabels && submitted.predictionlabels);
        assert!(app.model.workflow.pending_start.is_none());
    }

    fn active_preparation(app: &App, feature: FeatureId) -> crate::generated::ModelUiState {
        let mut active = accepted_model_for(&app.model, app.settings.draft().unwrap(), feature);
        active.active = true;
        active.terminal.outcome = crate::generated::ModelSelectionOutcome::Idle;
        active
    }

    fn model_event(app: &mut App, snapshot: crate::generated::ModelUiState) {
        app.model
            .reduce_event(crate::generated::ApplicationEvent::ModelModelChanged(
                crate::generated::ModelChanged { snapshot },
            ));
        app.advance_start();
    }

    #[test]
    fn fresh_scratch_start_waits_for_its_matching_preparation() {
        let (mut app, mut capture) = start_app();
        let mut snapshot = app.model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.settingsstate.workflows.train.request.fromscratch = true;
        app.model
            .project_settings_snapshot(snapshot.clone())
            .unwrap();
        app.settings.install(&snapshot);
        app.request_start(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        let pending = app.model.workflow.pending_start.as_ref().unwrap();
        assert!(
            matches!(&pending.inputs, crate::view_model::StartInputs::Train(train) if train.request.fromscratch)
        );
        assert!(pending.resume_checkpoint.is_none());
        assert!(capture.try_recv().is_err());
        let prepared =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        assert!(prepared.selection.key.fromscratch);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(prepared)),
        );
        app.advance_start();
        next_intent(&mut capture, ApplicationIntentEndpoint::TrainingStart);
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn scratch_edit_cancels_owned_preparation_and_discards_late_pretrained_completion() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        let active = active_preparation(&app, FeatureId::Train);
        let accepted =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(active)),
        );
        let mut component = crate::view::train::Component::default();
        let outcome = component
            .update(
                app.settings.state_mut(),
                None,
                crate::view::train::Message::FromScratch(true),
            )
            .unwrap()
            .unwrap();
        drop(app.on_train(outcome));
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation
                .cancelled()
        );
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            crate::view_model::ContinuationMode::Transfer
        );
        model_event(&mut app, accepted);
        assert!(
            !app.model
                .model_selection_matches(app.settings.draft().unwrap(), FeatureId::Train)
        );
        while let Ok(record) = capture.try_recv() {
            if let CapturedRecord::Intent(intent) = record {
                assert_ne!(
                    crate::generated::decode_application_intent_endpoint(intent.endpoint_id),
                    Some(ApplicationIntentEndpoint::TrainingStart)
                );
            }
        }
    }

    #[test]
    fn scratch_mode_discards_pending_checkpoint_inspection_and_hidden_resume_choice() {
        let (mut app, _capture) = start_app();
        let checkpoint = select_resumable(&mut app);
        app.model.workflow.train_continuation.begin(81);
        let mut component = crate::view::train::Component::default();
        for checked in [true, false] {
            let outcome = component
                .update(
                    app.settings.state_mut(),
                    None,
                    crate::view::train::Message::FromScratch(checked),
                )
                .unwrap()
                .unwrap();
            drop(app.on_train(outcome));
            assert_eq!(
                app.model.workflow.train_continuation.mode,
                crate::view_model::ContinuationMode::Transfer
            );
            assert!(app.model.workflow.train_continuation.checkpoint().is_none());
            assert!(
                app.settings
                    .draft()
                    .unwrap()
                    .workflows
                    .train
                    .request
                    .resumepath
                    .is_empty()
            );
        }
        app.model.workflow.train_continuation.reply(
            81,
            crate::generated::TrainingCheckpointInspection {
                generation: 1,
                path: checkpoint.path.clone(),
                status: crate::generated::TrainingInspectionStatus::Ready,
                checkpoint: Some(checkpoint),
                error: String::new(),
            },
        );
        assert!(app.model.workflow.train_continuation.checkpoint().is_none());
    }

    #[test]
    fn owned_preparation_receives_one_stop_before_or_after_select_admission() {
        for (feature, stop_endpoint) in [
            (FeatureId::Train, ApplicationIntentEndpoint::TrainingStop),
            (
                FeatureId::Validate,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            (FeatureId::Predict, ApplicationIntentEndpoint::PredictStop),
        ] {
            for stop_before_reply in [true, false] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(feature);
                app.request_start(feature);
                let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
                let active = active_preparation(&app, feature);
                if stop_before_reply {
                    assert!(!app.guard_compute_stop(feature, stop_endpoint));
                    assert!(!app.guard_compute_stop(feature, stop_endpoint));
                    app.advance_start();
                    assert!(capture.try_recv().is_err());
                }
                app.model.reduce_reply(
                    select.correlation,
                    Ok(crate::generated::ApplicationReply::ModelSelect(
                        active.clone(),
                    )),
                );
                app.advance_start();
                if !stop_before_reply {
                    assert!(capture.try_recv().is_err());
                    assert!(!app.guard_compute_stop(feature, stop_endpoint));
                }
                let stop = next_intent(&mut capture, ApplicationIntentEndpoint::ModelStop);
                assert!(!app.guard_compute_stop(feature, stop_endpoint));
                app.advance_start();
                app.request_start(feature);
                assert!(capture.try_recv().is_err());
                let mut stopping = active.clone();
                stopping.terminal.outcome =
                    crate::generated::ModelSelectionOutcome::CancellationRequested;
                let mut terminal = active;
                terminal.active = false;
                terminal.terminal.outcome = crate::generated::ModelSelectionOutcome::Cancelled;
                if stop_before_reply {
                    model_event(&mut app, terminal.clone());
                    assert!(!app.guard_compute_stop(feature, stop_endpoint));
                    assert!(app.model.workflow.pending_start.is_some());
                    assert!(capture.try_recv().is_err());
                }
                app.model.reduce_reply(
                    stop.correlation,
                    Ok(crate::generated::ApplicationReply::ModelStop(stopping)),
                );
                app.advance_start();
                assert!(!app.guard_compute_stop(feature, stop_endpoint));
                assert!(capture.try_recv().is_err());
                if !stop_before_reply {
                    model_event(&mut app, terminal);
                }
                assert!(app.model.workflow.pending_start.is_none());
                assert!(capture.try_recv().is_err());
            }
        }
    }

    #[test]
    fn terminal_event_before_select_reply_retires_cancellation_without_stop_or_launch() {
        for outcome in [
            crate::generated::ModelSelectionOutcome::Accepted,
            crate::generated::ModelSelectionOutcome::Rejected,
            crate::generated::ModelSelectionOutcome::Cancelled,
        ] {
            let (mut app, mut capture) = start_app();
            app.request_start(FeatureId::Train);
            let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
            let active = active_preparation(&app, FeatureId::Train);
            assert!(
                !app.guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop)
            );
            let mut terminal = active.clone();
            terminal.active = false;
            terminal.terminal.outcome = outcome;
            model_event(&mut app, terminal);
            assert!(
                !app.guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop)
            );
            assert!(capture.try_recv().is_err());
            app.model.reduce_reply(
                select.correlation,
                Ok(crate::generated::ApplicationReply::ModelSelect(active)),
            );
            app.advance_start();
            assert!(app.model.workflow.pending_start.is_none());
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn stop_does_not_cancel_a_preexisting_independent_model_select() {
        let (mut app, mut capture) = start_app();
        app.request_model(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        app.request_start(FeatureId::Train);
        assert_eq!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation,
            StartPreparation::Waiting
        );
        assert!(!app.guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop));
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
        let accepted =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
        );
        app.advance_start();
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn cancellation_never_stops_a_newer_model_generation() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        let owned = active_preparation(&app, FeatureId::Train);
        assert!(!app.guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop));
        let mut unrelated = owned.clone();
        unrelated.generation += 1;
        model_event(&mut app, unrelated);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(owned)),
        );
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn rejected_owned_select_retires_cancellation_without_stopping_other_work() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        assert!(!app.guard_compute_stop(FeatureId::Train, ApplicationIntentEndpoint::TrainingStop));
        app.model.reduce_reply(
            select.correlation,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Busy,
                detail: "A separate model operation was admitted first.".to_owned(),
            }),
        );
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        assert_eq!(
            app.model.notices.latest().unwrap().detail,
            "A separate model operation was admitted first."
        );
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn failed_start_submissions_retire_pending_work_and_keep_transport_error() {
        for endpoint in [
            ApplicationIntentEndpoint::TrainingPrepareResume,
            ApplicationIntentEndpoint::ModelSelect,
            ApplicationIntentEndpoint::TrainingStart,
            ApplicationIntentEndpoint::ModelStop,
        ] {
            let (mut app, mut capture) = start_app();
            match endpoint {
                ApplicationIntentEndpoint::TrainingPrepareResume => {
                    select_resumable(&mut app);
                }
                ApplicationIntentEndpoint::TrainingStart => {
                    app.model.model_snapshot = Some(accepted_model_for(
                        &app.model,
                        app.settings.draft().unwrap(),
                        FeatureId::Train,
                    ));
                }
                ApplicationIntentEndpoint::ModelStop => {
                    app.request_start(FeatureId::Train);
                    let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
                    let active = active_preparation(&app, FeatureId::Train);
                    app.model.reduce_reply(
                        select.correlation,
                        Ok(crate::generated::ApplicationReply::ModelSelect(active)),
                    );
                }
                _ => {}
            }
            app.connection = None;
            if endpoint == ApplicationIntentEndpoint::ModelStop {
                assert!(
                    !app.guard_compute_stop(
                        FeatureId::Train,
                        ApplicationIntentEndpoint::TrainingStop
                    )
                );
            } else {
                app.request_start(FeatureId::Train);
            }
            assert!(app.model.workflow.pending_start.is_none());
            assert!(!app.model.has_pending(endpoint));
            assert_eq!(
                app.model.notices.latest().unwrap().detail,
                "browser connection is not ready"
            );
            app.advance_start();
            assert!(capture.try_recv().is_err());
        }
    }

    #[test]
    fn input_edits_keep_owned_cancellation_until_select_settles() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        let active = active_preparation(&app, FeatureId::Train);
        let schedule = app
            .settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowstrainrequesttraincompiledpath(
                    draft,
                    "/other/train.bin".into(),
                )
            })
            .unwrap();
        drop(app.handle_settings_schedule(schedule));
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation
                .cancelled()
        );
        assert!(capture.try_recv().is_err());
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(active)),
        );
        app.advance_start();
        next_intent(&mut capture, ApplicationIntentEndpoint::ModelStop);
        assert!(capture.try_recv().is_err());
    }

    #[test]
    fn route_and_connection_replacement_retire_unlaunched_work() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        next_intent(&mut capture, ApplicationIntentEndpoint::ModelSelect);
        app.workspace.select(FeatureId::Predict);
        app.advance_start();
        // CLEANUP-IGNORE: Route changes independently assert cancellation, as do input edits.
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation
                .cancelled()
        );
        assert!(capture.try_recv().is_err());
        app.model.peer_connected();
        assert!(app.model.workflow.pending_start.is_none());
    }
}
