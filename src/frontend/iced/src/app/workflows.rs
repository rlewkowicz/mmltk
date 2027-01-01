use super::*;
use crate::view_model::{IntentRegistration, StartInputs, StartPreparation};

impl App {
    /// Reconcile the prediction total with editable settings and report any validation problem.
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

    /// Apply a successful editor outcome and manage the originating editor's validation notice.
    fn deliver_editor_action<T>(
        &mut self,
        editor: FeatureId,
        result: Result<Option<T>, String>,
        recovered: impl FnOnce(&T) -> bool,
        apply: impl FnOnce(&mut Self, T) -> Task<Message>,
    ) -> Task<Message> {
        let origin = crate::view_model::notices::Origin::Editor(editor);
        match result {
            Ok(Some(outcome)) => {
                if recovered(&outcome) {
                    self.model.notices.clear_condition(origin);
                }
                apply(self, outcome)
            }
            Ok(None) => Task::none(),
            Err(detail) => {
                self.model.report_error(origin, UiError::invalid(detail));
                Task::none()
            }
        }
    }

    /// Route workspace messages through their owning editor and schedule resulting effects.
    pub(super) fn on_workspace(&mut self, message: crate::view::router::Message) -> Task<Message> {
        use crate::view::{
            annotation, explore, export, live, predict, router::Message as Action, train, validate,
        };

        // Keyboard resolution is asynchronous. Recheck the interaction that
        // requested it before touching the persistent page or its notices.
        if let Action::Annotation(annotation::Message::ShortcutResolved {
            interaction_revision,
            ..
        }) = &message
            && (*interaction_revision != self.interaction_revision
                || self.interaction_revision == u64::MAX
                || self.status.open
                || self.modal_active())
        {
            return Task::none();
        }
        let modal_active = self.modal_active();
        if modal_active && matches!(&message, Action::Navigation(_)) {
            return Task::none();
        }
        if self.status.open
            && matches!(
                &message,
                Action::Annotation(annotation::Message::Shortcut(_))
            )
        {
            return Task::none();
        }

        let settings = self.settings.state_mut();
        settings.prepare_workspace_edits(
            &self.model,
            (!modal_active).then_some(self.workspace.active()),
        );
        match message {
            Action::Navigation(feature) => {
                let task = self.transition_page(feature);
                if let Some(integration) = self.integration.as_mut() {
                    integration.observe_reporting(|reporting| {
                        reporting.observe_navigation_outcome(feature, self.workspace.active());
                    });
                }
                task
            }
            Action::Train(action) => {
                let outcome = self.workspace.train.update(settings, action);
                self.deliver_editor_action(
                    FeatureId::Train,
                    outcome,
                    |edit| matches!(edit, train::Outcome::SettingsEdited(_)),
                    Self::on_train,
                )
            }
            Action::Validate(action) => {
                let outcome = self.workspace.validate.update(settings, action);
                self.deliver_editor_action(
                    FeatureId::Validate,
                    outcome,
                    |edit| matches!(edit, validate::Outcome::SettingsEdited(_)),
                    Self::on_validate,
                )
            }
            Action::Predict(action) => {
                let outcome = self.workspace.predict.update(settings, action);
                self.deliver_editor_action(
                    FeatureId::Predict,
                    outcome,
                    |edit| matches!(edit, predict::Outcome::SettingsEdited(_)),
                    Self::on_predict,
                )
            }
            Action::Live(action) => {
                if self.workspace.active() != FeatureId::Live {
                    return Task::none();
                }
                let outcome =
                    self.workspace
                        .live_editor()
                        .update(&mut self.model, settings, action);
                self.deliver_editor_action(
                    FeatureId::Live,
                    outcome,
                    |edit| matches!(edit, live::Outcome::SettingsEdited(_)),
                    Self::on_live,
                )
            }
            Action::Export(action) => {
                let outcome = self.workspace.export.update(settings, action);
                self.deliver_editor_action(
                    FeatureId::Export,
                    outcome,
                    |edit| matches!(edit, export::Outcome::SettingsEdited(_)),
                    Self::on_export,
                )
            }
            Action::Explore(action) => {
                let outcome =
                    self.workspace
                        .explore_editor()
                        .update(&mut self.model, settings, action);
                self.deliver_editor_action(
                    FeatureId::Explore,
                    outcome,
                    |edit| {
                        matches!(
                            edit,
                            explore::Outcome::SettingsEdited(_)
                                | explore::Outcome::FilterEdited(_)
                                | explore::Outcome::AugmentationUpdated(_)
                                | explore::Outcome::DetailUpdated(_)
                                | explore::Outcome::OverlayUpdated(_)
                        )
                    },
                    Self::on_explore,
                )
            }
            Action::Annotation(action) => {
                let outcome =
                    self.workspace
                        .review_editor()
                        .update(&mut self.model, settings, action);
                self.deliver_editor_action(
                    FeatureId::Annotate,
                    outcome,
                    |edit| {
                        matches!(
                            edit,
                            annotation::Outcome::SettingsEdited(_)
                                | annotation::Outcome::EditRequested(_)
                        )
                    },
                    Self::on_annotation,
                )
            }
        }
    }

    /// Capture workflow inputs and initiate preparation for an eligible start.
    fn request_start(&mut self, feature: FeatureId) {
        if !self
            .settings
            .draft()
            .is_some_and(|draft| self.model.compute_start_available(draft, feature))
        {
            return;
        }
        let draft = self.settings.draft().unwrap();
        let inputs = match feature {
            FeatureId::Train => {
                let train = &draft.workflows.train;
                let workflow = &mut self.model.workflow;
                let resume = workflow.train_continuation.resume_checkpoint(train);
                workflow.output.start(
                    train,
                    self.model
                        .file_dialog
                        .as_ref()
                        .map(|dialog| dialog.generation),
                    workflow.training.as_ref().unwrap().local.generationfrontier,
                    resume,
                );
                let resume_checkpoint = resume.map(|checkpoint| checkpoint.path.clone());
                self.workspace.sync_workflows(&mut self.model);
                StartInputs::Train {
                    settings: train.clone(),
                    resume_checkpoint,
                }
            }
            FeatureId::Validate => StartInputs::validate(
                draft,
                self.workspace.validate.capture_preview(
                    self.model.workflow.validation.as_ref(),
                    draft.workflows.validate.display.clone(),
                ),
            ),
            FeatureId::Predict => {
                let predict = &draft.workflows.predict;
                StartInputs::predict(
                    predict,
                    crate::view::predict::output::matching_count(&self.model, predict),
                )
            }
            _ => return,
        };
        self.model.workflow.pending_start = Some(crate::view_model::PendingStart::new(inputs));
        self.settings.state_mut().debounce.disarm();
        self.flush_settings_edits();
        self.advance_start();
    }

    /// Advance the training selection as continuation and output choices become available.
    fn advance_training_selection(&mut self) {
        if self.settings_unsettled() {
            return;
        }
        let Some(train) = self.settings.draft().map(|draft| &draft.workflows.train) else {
            return;
        };
        let browse = self.model.file_dialog.as_ref()
            .and_then(super::model_selection::selected_file)
            .filter(|selected| {
                !train.output.automatic
                    && selected.path == train.output.directory
                    && matches!(selected.target,
                        crate::generated::FileDialogTarget::SettingsFieldTarget(target)
                        if target.stableid == crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id)
            })
            .map(|selected| selected.dialog.generation);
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
                match super::model_selection::select_artifact(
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
            .preparation(FeatureId::Train)
            .is_some_and(|state| {
                matches!(
                    state,
                    StartPreparation::Restoring { .. } | StartPreparation::Restored { .. }
                )
            });
        let can_inspect = !restoring
            && self
                .model
                .current_native_operation(FeatureId::Train)
                .is_none();
        if can_inspect {
            self.model
                .workflow
                .train_continuation
                .synchronize(train, self.model.workflow.training.as_ref());
        }
        if can_inspect
            && self
                .model
                .workflow
                .output
                .restore_history(train, &self.model.workflow.train_continuation)
        {
            self.workspace.sync_workflows(&mut self.model);
        }
        if self.model.training_family_pending() {
            return;
        }
        if can_inspect
            && self
                .model
                .workflow
                .train_continuation
                .needs_inspection(train)
        {
            let path = train.request.weightspath.clone();
            let registered = self
                .model
                .register_intent(request::TrainingInspectCheckpoint(
                    crate::generated::TrainingCheckpointQuery { path },
                ));
            let _ = self.submit_registered_intent(registered, |workflow, correlation| {
                workflow.train_continuation.begin(correlation);
            });
            return;
        }
        if can_inspect && self.model.workflow.train_continuation.cancel_needed {
            let registered = self
                .model
                .register_intent(request::TrainingCancelCheckpointInspection);
            let _ = self.submit_registered_intent(registered, |workflow, _| {
                workflow.train_continuation.cancel_needed = false;
            });
            return;
        }
        // A matching Resume finishes its existing read before the worker can
        // append another attempt. Failed or absent history never blocks Start.
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                pending.preparation != StartPreparation::ResumeQueued
                    || !pending.inputs.matches(self.settings.draft().unwrap())
            })
        {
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
            let registered = self.model.register_intent(request::TrainingOpenRun(
                crate::generated::TrainingDirectoryQuery { directory },
            ));
            let _ = self.submit_registered_intent(registered, |workflow, correlation| {
                workflow.output.saved_mut().unwrap().load =
                    crate::view_model::HistoryLoad::Opening(correlation);
            });
            return;
        }
        if let Some(run) = &saved.run
            && run.run.is_some()
            && saved.page.as_ref().is_none_or(|page| page.more)
        {
            let query = crate::generated::TrainingHistoryQuery {
                generation: run.generation,
                cursor: saved.page.as_ref().map_or(0, |page| page.nextcursor),
                count: crate::generated::default_request_trainingHistorycount()
                    .expect("native training history page size"),
            };
            let registered = self.model.register_intent(request::TrainingHistory(query));
            let _ = self.submit_registered_intent(registered, |workflow, correlation| {
                workflow.output.saved_mut().unwrap().load =
                    crate::view_model::HistoryLoad::Paging(correlation);
            });
        }
    }

    /// Record the preparation correlation before dispatch and abandon the pending start on refusal.
    fn submit_start_preparation(
        &mut self,
        registered: IntentRegistration,
        preparation: impl FnOnce(u64) -> StartPreparation,
    ) {
        let submitted = self.submit_registered_intent(registered, |workflow, correlation| {
            let pending = workflow.pending_start.as_mut().unwrap();
            pending.preparation = preparation(correlation);
        });
        if submitted.is_none() {
            self.model.workflow.pending_start = None;
        }
    }

    /// Advance selection and preparation before settling any pending training output.
    pub(super) fn advance_start(&mut self) {
        self.advance_training_selection();
        self.advance_start_preparation();
        self.settle_training_output();
    }

    /// Reconcile pending output generation against preparation, submission and native training
    /// progress.
    fn settle_training_output(&mut self) {
        if self.model.workflow.output.pending_generation().is_none() {
            return;
        }
        let submitted = self.model.execution_start_pending(FeatureId::Train);
        let workflow = &mut self.model.workflow;
        let preparing = workflow
            .preparation(FeatureId::Train)
            .is_some_and(|state| !state.cancelled());
        if let Some(training) = &workflow.training
            && workflow
                .output
                .settle_start(training.local.generationfrontier, preparing, submitted)
        {
            self.workspace.sync_workflows(&mut self.model);
        }
    }

    /// Drive a pending start through settings and model readiness toward execution.
    fn advance_start_preparation(&mut self) {
        if self.model.workflow.settling_start().is_some() {
            self.flush_settings_edits();
        }
        let Some(pending) = self.model.workflow.pending_start.as_ref() else {
            return;
        };
        let feature = pending.inputs.feature();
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
        if let StartPreparation::Restored { prior_revision } = pending.preparation {
            let Some(path) = pending.inputs.resume_checkpoint() else {
                return;
            };
            if self.settings_unsettled()
                || self
                    .model
                    .settings_snapshot
                    .as_ref()
                    .is_none_or(|snapshot| snapshot.revision <= prior_revision)
                || self.settings.draft().is_none_or(|draft| {
                    let train = &draft.workflows.train;
                    train.request.resumepath != *path
                        || train.request.weightspath != *path
                        || train.modelsource != crate::generated::ModelSelectionSource::Custom
                })
            {
                return;
            }
            let draft = self.settings.draft().unwrap();
            let pending = self.model.workflow.pending_start.as_mut().unwrap();
            pending.inputs.refresh(draft);
            pending.preparation = StartPreparation::Waiting;
            self.model
                .workflow
                .train_continuation
                .bind(&draft.workflows.train);
        }
        let pending = self.model.workflow.pending_start.as_ref().unwrap();
        let Some(draft) = self.settings.draft() else {
            return;
        };
        let train = &draft.workflows.train;
        let continuation = &self.model.workflow.train_continuation;
        if !pending.inputs.matches(draft)
            || (feature == FeatureId::Train
                && (!continuation.can_start(train)
                    || continuation
                        .resume_checkpoint(train)
                        .map(|checkpoint| &checkpoint.path)
                        != pending.inputs.resume_checkpoint()))
        {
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
        if pending.preparation == StartPreparation::ResumeQueued
            && let Some(path) = pending.inputs.resume_checkpoint().cloned()
        {
            let Some(prior_revision) = self
                .model
                .settings_snapshot
                .as_ref()
                .map(|snapshot| snapshot.revision)
            else {
                return;
            };
            let registered = self.model.register_intent(request::TrainingPrepareResume(
                crate::generated::TrainingCheckpointQuery { path },
            ));
            self.submit_start_preparation(registered, |correlation| StartPreparation::Restoring {
                prior_revision,
                correlation,
                cancelled: false,
            });
            return;
        }
        if self.model.model_request_pending() {
            return;
        }
        if pending.inputs.resume_checkpoint().is_none()
            && !self.model.model_selection_matches(draft, feature)
        {
            let Some(snapshot) = self.model.model_snapshot.as_ref() else {
                return;
            };
            if snapshot.active {
                return;
            }
            if matches!(pending.preparation, StartPreparation::Active { .. }) {
                self.model.workflow.pending_start = None;
                return;
            }
            let Some(receipt) = self.model.model_selection_receipt(feature, draft) else {
                return;
            };
            let registered = self.model.register_model_select_intent(receipt);
            self.submit_start_preparation(registered, |correlation| StartPreparation::Selecting {
                correlation,
                cancelled: false,
            });
            return;
        }
        let pending = self.model.workflow.pending_start.take().unwrap();
        let _ = match pending.inputs {
            StartInputs::Train {
                resume_checkpoint: Some(path),
                ..
            } => self.submit_intent(request::TrainingResume(
                crate::generated::TrainingCheckpointQuery { path },
            )),
            StartInputs::Train {
                resume_checkpoint: None,
                ..
            } => self.submit_intent(request::TrainingStart(Train {})),
            StartInputs::Validate { preview, .. } => self.submit_intent(request::ValidationStart(
                crate::generated::ValidateWorkflowIntent { preview },
            )),
            StartInputs::Predict { request, .. } => {
                self.submit_intent(request::PredictStart(request))
            }
        };
    }

    /// Progress cancellation of a pending start as earlier preparation work settles.
    pub(super) fn advance_start_cancellation(&mut self) {
        let Some(pending) = self.model.workflow.pending_start.as_ref() else {
            return;
        };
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
        let registered = self.model.register_model_stop_intent();
        self.submit_start_preparation(registered, |correlation| StartPreparation::Stopping {
            generation,
            correlation,
        });
    }

    /// Check current inputs and model readiness, distinguishing busy state from missing
    /// preparation.
    pub(super) fn guard_compute_start(&mut self, page: FeatureId) -> bool {
        let Some(actions) = ApplicationModel::compute_endpoints(page) else {
            return false;
        };
        let endpoint = actions.start;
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

    /// Cancel preparation first and return true only when a native stop was actually submitted.
    pub(super) fn request_compute_stop(&mut self, page: FeatureId) -> bool {
        use request::Intent;
        let Some(actions) = ApplicationModel::compute_endpoints(page) else {
            return false;
        };
        let endpoint = actions.stop;
        self.model.begin_admission(endpoint);
        if self.model.workflow.cancel_start_for(page) {
            self.advance_start_cancellation();
            self.settle_training_output();
            return false;
        }
        if !self.model.compute_stop_available(page) {
            self.model.report_admission_error(
                endpoint,
                UiError::busy("The operation is inactive or already changing state."),
            );
            return false;
        }
        match endpoint {
            request::TrainingStop::ENDPOINT => self.submit_intent(request::TrainingStop(Train {})),
            request::ValidationStop::ENDPOINT => self.submit_intent(request::ValidationStop),
            request::PredictStop::ENDPOINT => self.submit_intent(request::PredictStop(
                crate::generated::PredictWorkflowIntent {
                    preview: crate::generated::default_request_predictStartpreview().unwrap(),
                    saving: crate::generated::default_request_predictStartsaving().unwrap(),
                    compiledpopulation: 0,
                },
            )),
            request::ExportSystemStop::ENDPOINT => self.submit_intent(request::ExportSystemStop),
            _ => unreachable!("compute Stop must carry a typed stop request"),
        }
        .is_some()
    }

    /// Submit an available typed operation or report its lazily constructed refusal.
    fn submit_guarded<I: request::Intent>(
        &mut self,
        request: I,
        available: bool,
        refusal: impl FnOnce() -> UiError,
    ) {
        self.model.begin_admission(I::ENDPOINT);
        if available {
            let _ = self.submit_intent(request);
        } else {
            self.model.report_admission_error(I::ENDPOINT, refusal());
        }
    }

    /// Translate training editor outcomes into settings changes and workflow requests.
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
                    || self.settings.draft().is_none_or(|draft| {
                        let train = &draft.workflows.train;
                        train.request.fromscratch
                            || !self.model.workflow.train_continuation.allows(train, mode)
                    })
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
                self.advance_training_selection();
                self.settle_training_output();
            }

            crate::view::train::Outcome::CompileRequested => {
                self.submit_guarded(
                    request::DatasetCompile(Train {}),
                    !self.settings.has_local_edits() && self.model.dataset_compile_available(),
                    || UiError::busy("Dataset compilation is unavailable or already active."),
                );
            }
            crate::view::train::Outcome::StartRequested => {
                self.request_start(FeatureId::Train);
            }
            crate::view::train::Outcome::DatasetStopRequested => {
                self.submit_guarded(
                    request::DatasetStop,
                    self.model.dataset_stop_available(),
                    || UiError::busy("Dataset compilation is inactive or already changing state."),
                );
            }
            crate::view::train::Outcome::TrainingStopRequested => {
                self.request_compute_stop(FeatureId::Train);
            }
            crate::view::train::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::train::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteFind,
            ) => {
                self.submit_guarded(
                    request::TrainingQuery(crate::generated::ProviderQueryIntent {}),
                    !self.settings_unsettled() && self.model.provider_query_available(),
                    || UiError::busy("Provider query is unavailable."),
                );
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteClear,
            ) => {
                self.submit_guarded(
                    request::TrainingClear(crate::generated::ProviderClearIntent {}),
                    self.model.provider_clear_available(),
                    || {
                        UiError::busy(
                            "Provider offers are unavailable or cancellation is already requested.",
                        )
                    },
                );
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteSelect(offer),
            ) => {
                self.select_provider_offer(offer);
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteStart,
            ) => {
                self.submit_guarded(
                    request::TrainingStartRemote(crate::generated::ProviderStartIntent {}),
                    !self.settings.has_local_edits() && self.model.remote_start_available(),
                    || UiError::busy("Remote start is unavailable."),
                );
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteStop,
            ) => {
                self.submit_guarded(
                    request::TrainingStopRemote(crate::generated::ProviderStopIntent {}),
                    self.model.remote_stop_available(),
                    || UiError::busy("Remote stop is unavailable."),
                );
            }
            crate::view::train::Outcome::Remote(
                crate::studio::remote_training::Action::RemoteRetry,
            ) => {
                self.submit_guarded(
                    request::TrainingRetryReconciliation,
                    self.model.remote_retry_available(),
                    || UiError::busy("Remote reconciliation is unavailable."),
                );
            }
        }
        Task::none()
    }

    /// Select an available provider offer only after local settings edits settle.
    pub(super) fn select_provider_offer(
        &mut self,
        identity: crate::generated::ProviderOfferIdentity,
    ) {
        let available =
            !self.settings.has_local_edits() && self.model.provider_select_available(&identity);
        self.submit_guarded(request::TrainingSelect(identity), available, || {
            UiError::invalid("The selected provider offer is no longer available.")
        });
    }

    /// Handle validation controls and sample selection from the validation workspace.
    pub(super) fn on_validate(&mut self, outcome: crate::view::validate::Outcome) -> Task<Message> {
        match outcome {
            crate::view::validate::Outcome::Sample(message) => {
                use crate::view::validate::samples::Message as Sample;
                match message {
                    Sample::Select(_) | Sample::Close => {
                        if !self.model.validation_navigation_available() {
                            return Task::none();
                        }
                        let submitted = if let Sample::Select(identity) = message {
                            self.submit_intent(request::ValidationSelectSample(identity))
                        } else {
                            self.submit_intent(request::ValidationCloseDetail)
                        };
                        if submitted.is_some() {
                            self.abandon_viewer();
                            self.model.set_foreground_visual(Some(
                                crate::generated::PresentationSourceKind::Validation,
                            ));
                        }
                    }
                    Sample::Overlays(overlays) => {
                        let _ = self.submit_intent(request::ValidationSetOverlays(overlays));
                    }
                    Sample::Upscale(kernel) => {
                        return self.on_product_action(
                            crate::view::image_viewer::ProductAction::Upscale(kernel),
                        );
                    }
                    Sample::OpenAnnotation => return self.copy_viewer_to_annotation(),
                    Sample::Atlas(_) | Sample::Fit | Sample::Original(_) | Sample::Labels(..) => {}
                }
            }
            crate::view::validate::Outcome::StartRequested => {
                self.request_start(FeatureId::Validate);
            }
            crate::view::validate::Outcome::StopRequested => {
                self.request_compute_stop(FeatureId::Validate);
            }
            crate::view::validate::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::validate::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    /// Route a product action to its owning workflow operation.
    fn on_product_action(
        &mut self,
        action: crate::view::image_viewer::ProductAction,
    ) -> Task<Message> {
        match action {
            crate::view::image_viewer::ProductAction::Annotate => {
                if self.hold_live_for_annotation() {
                    return Task::none();
                }
                return self.copy_viewer_to_annotation();
            }
            crate::view::image_viewer::ProductAction::Upscale(kernel) => {
                if self.model.select_viewer_upscale(kernel) {
                    self.dispatch_viewer_desired();
                }
            }
        }
        Task::none()
    }
    /// Process prediction settings and execution controls.
    pub(super) fn on_predict(&mut self, outcome: crate::view::predict::Outcome) -> Task<Message> {
        match outcome {
            crate::view::predict::Outcome::Product(action) => {
                return self.on_product_action(action);
            }
            crate::view::predict::Outcome::Inspect(path) => {
                let _ = self.submit_intent(request::PredictInspect(
                    crate::generated::PredictionSourceQuery { path },
                ));
            }
            crate::view::predict::Outcome::DialogRequested(id) => self.open_dialog(id),
            crate::view::predict::Outcome::StartRequested => {
                self.request_start(FeatureId::Predict);
            }
            crate::view::predict::Outcome::StopRequested => {
                self.request_compute_stop(FeatureId::Predict);
            }
            crate::view::predict::Outcome::PauseRequested(paused) => {
                if self.model.predict_pause_available() {
                    let _ = self.submit_intent(request::PredictPause(
                        crate::generated::PredictPauseIntent { paused },
                    ));
                }
            }
            crate::view::predict::Outcome::SettingsEdited(schedule) => {
                return self.handle_settings_schedule(schedule);
            }
        }
        Task::none()
    }

    /// Abandon pending annotation import, cancel cropping and finish deferred Live input before
    /// departure.
    pub(super) fn leave_live_workspace(&mut self) {
        self.live_annotation = None;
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

    /// Request crop cancellation only while the native edit can be cancelled.
    fn cancel_live_crop(&mut self) {
        if self.model.live_cancel_available() {
            let _ = self.submit_intent(request::LiveCancelCropEdit);
        }
    }

    /// Refresh video devices once while the Live device picker is active.
    pub(super) fn refresh_live_devices(&mut self) {
        if self.workspace.active() == FeatureId::Live
            && self.workspace.live_source() == crate::generated::LiveSource::VideoDevice
            && !self
                .model
                .has_pending(ApplicationIntentEndpoint::LiveRefreshVideoDevices)
        {
            let _ = self.submit_intent(request::LiveRefreshVideoDevices);
        }
    }

    /// Send the next Live preview and release its pending state if submission fails.
    pub(super) fn drain_live_preview(&mut self) {
        if self.workspace.active() != crate::generated::FeatureId::Live {
            return;
        }
        if let Some(request) = self.workspace.live_editor().next_preview(&self.model)
            && self
                .submit_intent(request::LivePreviewAssist(request))
                .is_none()
        {
            self.workspace.live_editor().preview_reply(false);
        }
    }

    /// Submit the next policy edit and return the resulting correlation to the Live editor.
    pub(super) fn drain_live_policy(&mut self) {
        let Some(edit) = self.workspace.live_editor().next_policy(&self.model) else {
            return;
        };
        let submitted = self.submit_intent(request::LiveEditPolicy(edit));
        self.workspace.live_editor().policy_sent(submitted);
    }

    /// Start the active phone source after the settings write and all coalesced edits settle.
    pub(super) fn start_phone_if_ready(&mut self) {
        if !self.phone_start_pending
            || self.settings.has_local_edits()
            || self
                .model
                .has_pending(ApplicationIntentEndpoint::SettingsUpdate)
        {
            return;
        }
        self.phone_start_pending = false;
        if self.workspace.active() == FeatureId::Live
            && self.workspace.live_source() == crate::generated::LiveSource::Phone
        {
            drop(self.on_live(crate::view::live::Outcome::StartRequested));
        }
    }

    /// Process Live capture controls, preview edits and workflow operations.
    pub(super) fn on_live(&mut self, outcome: crate::view::live::Outcome) -> Task<Message> {
        use crate::generated::*;
        use crate::view::live::Command;
        match outcome {
            crate::view::live::Outcome::Slot(request) => {
                let _ = self.submit_intent(request::SettingsLiveSlot(request));
            }
            crate::view::live::Outcome::Profile(request) => {
                if self
                    .submit_intent(request::SettingsLiveProfile(request))
                    .is_none()
                {
                    self.workspace.live_editor().profile_reply(false);
                }
            }
            crate::view::live::Outcome::SourceEdited(schedule) => {
                self.phone_start_pending = self.workspace.live_source() == LiveSource::Phone;
                if self.workspace.live_source() == LiveSource::VideoDevice {
                    self.refresh_live_devices();
                }
                let task = self.handle_settings_schedule(schedule);
                self.start_phone_if_ready();
                return task;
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
                let _ = match command {
                    Command::StartCollection => self.submit_intent(request::LiveStartCollection),
                    Command::StopCollection => self.submit_intent(request::LiveStopCollection),
                    Command::Hold(frame) => {
                        self.submit_intent(request::LiveHold(LiveHoldRequest { frame }))
                    }
                    Command::Resume => self.submit_intent(request::LiveResume),
                    Command::Keep(frame) => self.submit_intent(request::LiveKeep(frame)),
                    Command::AssistClick(click) => {
                        let submitted = self.submit_intent(request::LiveAssistClick(click.clone()));
                        if let Some(correlation) = submitted {
                            self.workspace.live_editor().admit_click(correlation, click);
                        }
                        submitted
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
                let started = self
                    .submit_intent(request::LiveStart(LiveStart {
                        source,
                        extent,
                        ratecap,
                    }))
                    .is_some();
                if started {
                    self.reconcile_presentation(false);
                }
            }
            crate::view::live::Outcome::BeginCrop => {
                if self
                    .model
                    .live_crop_available(crate::generated::LiveCaptureMode::Processing)
                    && self.submit_intent(request::LiveBeginCropEdit).is_some()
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
                    let _ = self.submit_intent(request::LiveApplyCrop(crop));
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
                    let _ = self.submit_intent(request::LiveUndoCrop(identity));
                }
            }
            crate::view::live::Outcome::StopRequested => {
                self.model
                    .begin_admission(ApplicationIntentEndpoint::LiveStop);
                if self.model.live_stop_available() {
                    let _ = self.submit_intent(request::LiveStop);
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

    /// Handle export editor outcomes and associated execution requests.
    pub(super) fn on_export(&mut self, outcome: crate::view::export::Outcome) -> Task<Message> {
        match outcome {
            crate::view::export::Outcome::StartRequested => {
                if self.guard_compute_start(FeatureId::Export) {
                    let _ = self.submit_intent(request::ExportSystemStart(
                        crate::generated::ExportWorkflowIntent {},
                    ));
                }
            }
            crate::view::export::Outcome::StopRequested => {
                self.request_compute_stop(FeatureId::Export);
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
    use crate::generated::{LiveStart, SettingsApplicationProjection, VisualFrame};
    use crate::transport_connection::Capture;
    use crate::view_model::test_support::{
        accepted_model_for, bootstrapped, encoder_pretraining, expected_lineage, source_catalog,
    };

    // Installing a Live fixture may select its foreground and request native
    // catalog or device state. An edit or a capture command is never setup.
    const LIVE_SETUP: [ApplicationIntentEndpoint; 3] = [
        ApplicationIntentEndpoint::PresentationSelect,
        ApplicationIntentEndpoint::LiveReadCatalog,
        ApplicationIntentEndpoint::LiveRefreshVideoDevices,
    ];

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

    fn populate_training_dashboard(app: &mut App) -> crate::generated::TrainingMetricSource {
        use crate::view::metrics::{Message, tests::source_page};
        let mut catalog = source_catalog();
        let source = crate::integration_control::training_fixture::metric_source(1);
        catalog.available.push(source.clone());
        app.model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .catalog = catalog.clone();
        for epoch in 0..2 {
            let mut sample = source_page(&catalog, epoch).records.pop().unwrap();
            sample.droppedbefore = 0;
            app.model.workflow.training.as_mut().unwrap().metrics = Some(sample);
            app.workspace.sync_workflows(&mut app.model);
        }
        app.workspace
            .train
            .update(
                app.settings.state_mut(),
                crate::view::train::Message::Metrics(Message::Source(source.clone())),
            )
            .unwrap();
        assert_training_dashboard(app, &source);
        source
    }

    fn assert_training_dashboard(app: &App, source: &crate::generated::TrainingMetricSource) {
        let metrics = app.workspace.train.metrics();
        assert_eq!(metrics.retained_source_facts().unwrap().0, source);
        assert_eq!(
            metrics.evaluation_span().unwrap().map(|(step, _)| step),
            [0, 10]
        );
        assert!(metrics.visible_plot(None).is_some());
    }

    fn settle_start_settings(
        app: &mut App,
        capture: &mut Capture,
        update: Intent,
        saved: crate::generated::SettingsUiState,
    ) -> Intent {
        capture.expect_empty();
        app.model.reduce_reply(
            update.correlation,
            Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
        );
        app.settle_settings_reply(ApplicationIntentEndpoint::SettingsUpdate, true, false);
        app.advance_start();
        capture.expect_intent(ApplicationIntentEndpoint::ModelSelect)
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
        let inspection =
            capture.expect_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint);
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
            FeatureId::Live,
        ] {
            for event_first in [false, true] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(workflow);
                let path = "/tmp/custom.pt";
                let dialog =
                    selected_model_dialog(app.settings.draft().unwrap(), workflow, path, 1);
                drop(app.on_model_selection(
                    workflow,
                    crate::view::workflow::model_card::Message::WeightsBrowse,
                ));
                let opened = capture.expect_intent(ApplicationIntentEndpoint::FileDialogOpen);
                let reply = TransportEvent::IntentReply(IntentReply {
                    correlation: opened.correlation,
                    result: Ok(dialog.clone().into_application_transport_value()),
                });
                let event = TransportEvent::SystemEvent(Box::new(SystemEvent {
                    state_revision: 0,
                    delivery: crate::generated::EventDelivery::Critical,
                    event: crate::generated::ApplicationEvent::FileDialogFileDialogCompleted(
                        crate::generated::FileDialogCompleted { snapshot: dialog },
                    ),
                }));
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
                capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
                assert!(app.model.workflow.pending_start.is_none());
                capture.expect_empty();
                drop(app.on_transport(duplicate));
                assert_eq!(app.settings.state().queued_len(), 0);
                capture.expect_empty();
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
        let opened = capture.expect_intent(ApplicationIntentEndpoint::FileDialogOpen);
        drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
            correlation: opened.correlation,
            result: Ok(dialog.into_application_transport_value()),
        })));
        assert_eq!(app.settings.draft(), before.as_ref());
        capture.expect_empty();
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
            capture.expect_intent(endpoint);
            assert!(app.model.primary_action_active(page));
            drop(stop(&mut app));
            capture.expect_empty();
        }
    }

    #[test]
    fn reopening_live_with_phone_selected_waits_for_start() {
        use crate::generated::{ApplicationSnapshot, LiveSource};
        let (mut app, _task) = crate::app::boot();
        let (connection, _capture) = Connection::test_channel();
        drop(app.on_transport(TransportEvent::Connected(connection)));
        let mut snapshots = crate::view_model::test_support::bootstrap_snapshots();
        for snapshot in &mut snapshots {
            if let ApplicationSnapshot::Settings(settings) = snapshot {
                settings.settingsstate.currentview = FeatureId::Live;
                settings.settingsstate.workflows.live.source = LiveSource::Phone;
            }
        }
        drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
            input_epoch: 1,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots,
        })));
        assert_eq!(app.workspace.active(), FeatureId::Live);
        assert_eq!(app.workspace.live_source(), LiveSource::Phone);
        assert!(!app.model.has_pending(ApplicationIntentEndpoint::LiveStart));
        assert!(app.model.live_start_available(LiveSource::Phone));

        drop(app.on_workspace(crate::view::router::Message::Live(
            crate::view::live::Message::StartRequested,
        )));
        assert!(app.model.has_pending(ApplicationIntentEndpoint::LiveStart));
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
                let refresh =
                    capture.expect_intent(ApplicationIntentEndpoint::LiveRefreshVideoDevices);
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
            let updated = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
            let mut saved = app.model.settings_snapshot.clone().unwrap();
            saved.revision += 1;
            saved.settingsstate = app.settings.draft().unwrap().clone();
            app.model.reduce_reply(
                updated.correlation,
                Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
            );
            app.settle_settings_reply(ApplicationIntentEndpoint::SettingsUpdate, true, false);
            if source != LiveSource::Phone {
                drop(app.on_workspace(handled(crate::view::live::Message::StartRequested)));
            }
            let intent = capture.expect_intent(ApplicationIntentEndpoint::LiveStart);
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
            capture.expect_intent(ApplicationIntentEndpoint::PresentationSelect);
            drop(app.on_workspace(handled(crate::view::live::Message::StopRequested)));
            capture.expect_intent(ApplicationIntentEndpoint::LiveStop);
            app.rebase_page(FeatureId::Train);
            assert!(
                !app.model
                    .has_pending(ApplicationIntentEndpoint::LiveCancelCropEdit)
            );
        }
    }

    fn receive_live_state(app: &mut App, state: &crate::generated::LiveSnapshot) {
        drop(
            app.on_transport(TransportEvent::SystemEvent(Box::new(SystemEvent {
                state_revision: state.revision,
                delivery: crate::generated::EventDelivery::Critical,
                event: crate::generated::ApplicationEvent::LiveLiveChanged(
                    crate::generated::LiveChanged {
                        snapshot: state.clone(),
                    },
                ),
            }))),
        );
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
        let intent = capture.expect_intent(ApplicationIntentEndpoint::UpscaleStart);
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
                let mut image = PredictImageMetadata::fixture(
                    predict,
                    visual_frame(PresentationSourceKind::Predict, 10),
                );
                image.contentidentity = 73;
                product_surface(
                    &image.frame,
                    metadata::encode_product(ApplicationSystem::Predict, image.clone()),
                    None,
                    1,
                )
            } else {
                let screen = live_image(&state, 11, false);

                receive_live_state(&mut app, &state);
                live_surface(&screen, 1)
            };
            app.present_native_frame(previous.frame.unwrap());
            let old_read = surface::test_sample_read(previous.frame.unwrap());
            app.rebase_page(FeatureId::Live);
            state.revision += 1;
            state.capture.source = LiveSource::VideoDevice;
            state.capture.identity.session += 1;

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
            let _ = capture.take_unique_intents(LIVE_SETUP);
            live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
            assert_eq!(app.workspace.active(), FeatureId::Live);
            capture.expect_empty();
            assert!(!app.model.upscale_start_available());
            let mut camera = live_image(&state, 12, false);
            camera.document.meaningidentity = 74;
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
            let open = capture.expect_intent(ApplicationIntentEndpoint::AnnotationOpen);
            assert_eq!(
                open,
                crate::generated::encode_annotation_Open(open.correlation, expected).record
            );
            drop(old_read);
        }
        surface::reset_test_releases();
    }

    #[test]
    fn live_annotation_import_joins_hold_admission_and_exact_draw_without_stalling_capture() {
        use crate::application_codec::IntoApplicationValue;
        use crate::generated::*;
        use crate::presentation_surface::{self as surface, Placement};
        use crate::view_model::test_support::{live_image, live_surface, screen_editing};

        for order in [[0, 1, 2], [2, 1, 0], [1, 0, 2]] {
            for cancellation in [
                "none",
                "refused",
                "navigate",
                "disconnect",
                "source",
                "capture_kind",
                "crop",
            ] {
                surface::reset_test_releases();
                let (mut app, mut capture) = start_app();
                app.rebase_page(FeatureId::Live);
                let mut state = screen_editing();
                state.capture.mode = LiveCaptureMode::Processing;
                state.modelphase = LiveModelPhase::Ready;
                let draft = app.settings.draft().unwrap();
                state.admittedmodel = Some(LiveReadyModel {
                    dispatch: None,
                    deployment: None,
                    model: LiveModelSelection {
                        deployment: None,
                        selection: project_model_settings(draft, FeatureId::Live).unwrap(),
                        engine: draft.workflows.live.engine,
                    },
                    task: ModelTask::Segmentation,
                    generation: 8,
                    hasmasks: true,
                    haskeypoints: false,
                });
                receive_live_state(&mut app, &state);
                let mut initial = live_image(&state, 17, false);
                initial.analyzed = true;
                let mut display = live_surface(&initial, 1);
                display.crop = Some([3, 5, 173, 109]);
                app.present_native_frame(display.frame.unwrap());
                let initial_read = encode_live_draw(&mut app, display, Placement::Contain);
                if order[0] == 2 {
                    drop(initial_read);
                    assert!(app.model.live_draw().is_none());
                    assert!(app.model.live_controls().is_some());
                }
                let _ = capture.take_unique_intents(LIVE_SETUP);
                live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
                let hold = capture.expect_intent(ApplicationIntentEndpoint::LiveHold);
                assert_eq!(
                    hold,
                    encode_live_Hold(hold.correlation, LiveHoldRequest { frame: None }).record
                );
                assert_eq!(app.workspace.active(), FeatureId::Live);
                assert!(app.live_annotation.is_some());
                live_product(&mut app, crate::view::image_viewer::ProductAction::Annotate);
                capture.expect_empty();

                state.revision += 1;
                state.lifecyclerevision = state.revision;
                state.hold = LiveHoldPhase::Next;
                let reply = IntentReply {
                    correlation: hold.correlation,
                    result: if cancellation == "refused" {
                        Err(crate::protocol::ApplicationError {
                            category: ApplicationErrorCategory::Busy,
                            detail: "Capture selection changed".into(),
                        })
                    } else {
                        Ok(state.clone().into_application_transport_value())
                    },
                };
                if cancellation == "navigate" {
                    app.rebase_page(FeatureId::Train);
                } else if cancellation == "disconnect" {
                    app.retire_peer(UiError::transport("closed"));
                } else if cancellation == "source" {
                    state.capture.identity.session += 1;
                } else if cancellation == "capture_kind" {
                    state.capture.source = LiveSource::VideoDevice;
                } else if cancellation == "crop" {
                    state.capture.committed.x += 1;
                    state.capture.regions[0].x += 1;
                }
                state.revision += 1;
                state.lifecyclerevision = state.revision;
                state.hold = LiveHoldPhase::Held;
                state.heldselection = 1;
                let mut held = live_image(&state, 19, false);
                held.analyzed = true;
                state.heldframe = Some(held.frame.clone());
                let frozen = live_surface(&held, 2);
                let mut held_read = None;
                for event in order {
                    match event {
                        0 => drop(app.on_transport(TransportEvent::IntentReply(reply.clone()))),
                        1 => receive_live_state(&mut app, &state),
                        _ => {
                            app.present_native_frame(frozen.frame.unwrap());
                            if cancellation != "navigate" && cancellation != "disconnect" {
                                held_read =
                                    Some(encode_live_draw(&mut app, frozen, Placement::Contain));
                            }
                        }
                    }
                }
                let import = if cancellation == "disconnect" {
                    capture.expect_closed();
                    None
                } else {
                    let [opened, stop, resume, _, _, _] = capture.take_unique_intents([
                        ApplicationIntentEndpoint::AnnotationOpen,
                        ApplicationIntentEndpoint::LiveStop,
                        ApplicationIntentEndpoint::LiveResume,
                        ApplicationIntentEndpoint::PresentationSelect,
                        ApplicationIntentEndpoint::SettingsUpdate,
                        ApplicationIntentEndpoint::LiveReadCatalog,
                    ]);
                    assert!(stop.is_none() && resume.is_none());
                    opened
                };
                assert!(app.live_annotation.is_none(), "{cancellation} {order:?}");
                if cancellation == "none" {
                    let import = import.expect("one held-frame import");
                    let mut expected = display.annotation_request(&initial.frame);
                    expected.source = held.frame;
                    assert_eq!(
                        import,
                        encode_annotation_Open(import.correlation, expected).record
                    );
                    assert_eq!(app.workspace.active(), FeatureId::Annotate);
                    assert!(app.model.live_snapshot.as_ref().unwrap().running);
                } else {
                    assert!(import.is_none(), "{cancellation} {order:?}");
                    assert_ne!(app.workspace.active(), FeatureId::Annotate);
                }
                drop(held_read);
            }
        }
        surface::reset_test_releases();
    }

    #[test]
    fn live_upscale_uses_the_drawable_input_and_annotation_uses_the_encoded_output() {
        use crate::generated::{
            AnnotationOpen, ApplicationSystem, LiveCaptureMode, PresentationSourceKind,
            VisualRegion,
        };
        use crate::presentation_surface::{self as surface, Placement, metadata};
        use crate::view_model::test_support::{
            live_image, live_surface, product_surface, screen_editing, upscale_frame,
            upscale_metadata,
        };

        for derived in [false, true] {
            for replace_before_draw in [false, true] {
                surface::reset_test_releases();
                let (mut app, mut capture) = start_app();
                app.rebase_page(FeatureId::Live);
                let mut state = screen_editing();
                state.capture.mode = LiveCaptureMode::Processing;
                let mut input = live_image(&state, 17, false);
                input.document.meaningidentity = 41;

                receive_live_state(&mut app, &state);
                let (displayed, mut display) = if derived {
                    let output = upscale_frame(&input.frame, 19);
                    let image = upscale_metadata(
                        &input.frame,
                        output.clone(),
                        crate::generated::fixture_upscaleimagemetadata()
                            .unwrap()
                            .scene,
                    );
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
                    let mut replacement = live_image(&state, 21, false);
                    replacement.document.meaningidentity = input.document.meaningidentity + 1;
                    let next = live_surface(&replacement, 2);
                    app.present_native_frame(next.frame.unwrap());
                    _replacement_read = surface::test_sample_read(next.frame.unwrap());
                    state.revision += 1;

                    receive_live_state(&mut app, &state);
                    replacement
                } else {
                    input
                };
                let expected = AnnotationOpen {
                    learningprofile: String::new(),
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
                let _ = capture.take_unique_intents(LIVE_SETUP);
                use crate::generated::{UPSCALE_KERNEL_VALUES, UpscaleKernel, UpscaleRequest};
                use crate::view::image_viewer::ProductAction;
                let original = app.model.requested_upscale.clone();
                app.model.connection = crate::view_model::ConnectionState::Reconnecting;
                live_product(&mut app, ProductAction::Upscale(UpscaleKernel::RealPlksr));
                assert_eq!(app.model.requested_upscale, original);
                capture.expect_empty();
                app.model.connection = crate::view_model::ConnectionState::Connected;

                let cached = UpscaleRequest {
                    source: current.frame.clone(),
                    document: current.document.clone(),
                    kernel: UpscaleKernel::ShiftLut,
                };
                let snapshot = app.model.upscale_snapshot.as_mut().unwrap();
                snapshot.kernel = cached.kernel;
                snapshot.ready = true;

                let slot = UPSCALE_KERNEL_VALUES
                    .iter()
                    .position(|k| *k == cached.kernel)
                    .unwrap();
                snapshot.methods[slot].completed = Some(cached);
                snapshot.methods[slot].available = true;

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
                let open = capture.expect_intent(ApplicationIntentEndpoint::AnnotationOpen);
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
            let _ = capture.take_unique_intents(LIVE_SETUP);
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
            let first_preview = capture.expect_intent(ApplicationIntentEndpoint::LiveEditPolicy);
            let release = pointer(&app, &mut tree, Mouse::ButtonReleased(Button::Left), 18.0);
            drop(app.on_workspace(route(release)));
            let completed = app.workspace.live().displayed_policy(&live).clone();
            assert_ne!(completed.regions, live.policy.regions);
            reply(&mut app, first_preview);
            let commit = capture.expect_intent(ApplicationIntentEndpoint::LiveEditPolicy);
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
            let publication = TransportEvent::SystemEvent(Box::new(SystemEvent {
                state_revision: published.revision,
                delivery: EventDelivery::Critical,
                event: ApplicationEvent::SettingsSettingsChanged(SettingsChanged {
                    snapshot: published,
                }),
            }));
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
            capture.expect_empty();
            drag(&mut app, &mut tree, 4.0, 14.0);
            let preview = capture.expect_intent(ApplicationIntentEndpoint::LiveEditPolicy);
            let late_release = pointer(&app, &mut tree, Mouse::ButtonReleased(Button::Left), 18.0);
            assert_ne!(app.workspace.live().displayed_policy(&live), &live.policy);
            if rebase {
                app.rebase_page(FeatureId::Train);
            } else {
                drop(app.transition_page(FeatureId::Train));
            }
            assert_eq!(app.workspace.live().displayed_policy(&live), &live.policy);
            if rebase {
                capture.expect_empty();
            } else {
                let _ = capture.take_unique_intents([ApplicationIntentEndpoint::SettingsUpdate]);
            }
            reply(&mut app, preview);
            assert_eq!(app.workspace.active(), FeatureId::Train);
            let cancel = capture.expect_intent(ApplicationIntentEndpoint::LiveEditPolicy);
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
            let _ = replacement.take_unique_intents(LIVE_SETUP);
            drop(app.on_workspace(route(LiveMessage::Policy(
                crate::view::live::classes::Edit::Cancel,
            ))));
            let recovery = replacement.expect_intent(ApplicationIntentEndpoint::LiveEditPolicy);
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
            let stop = capture.expect_intent(ApplicationIntentEndpoint::LiveStop);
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
            capture.expect_empty();
            drop(app.on_workspace(router::Message::Live(live::Message::MaskOpacityFinished)));
            assert!(app.settings.state().debounce.pending().is_none());
            drop(app.on_settings(SettingsMessage::DebounceElapsed(opacity)));
            let first = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
            let mut authoritative = app.settings.draft().unwrap().clone();
            let generations =
                [0.3, 0.4, 0.5].map(|value| edit(&mut app, live::Message::Confidence(value)));
            app.flush_settings_edits();
            drop(app.on_settings(SettingsMessage::DebounceElapsed(generations[0])));
            capture.expect_empty();
            let settle = |app: &mut App| {
                let mut snapshot = app.model.settings_snapshot.clone().unwrap();
                snapshot.settingsstate = authoritative.clone();
                snapshot.revision += 1;
                app.model.reduce_reply(
                    first.correlation,
                    Ok(crate::generated::ApplicationReply::SettingsUpdate(snapshot)),
                );
                app.settle_settings_reply(ApplicationIntentEndpoint::SettingsUpdate, true, false);
            };
            if reply_before_timer {
                settle(&mut app);
            }
            capture.expect_empty();
            drop(app.on_settings(SettingsMessage::DebounceElapsed(generations[2])));
            assert!(app.settings.state().debounce.pending().is_none());
            if !reply_before_timer {
                capture.expect_empty();
                settle(&mut app);
            }
            let last = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
            let update =
                crate::generated::edit_workflowslivedisplayconfidence(&mut authoritative, 0.5);
            let expected = crate::generated::encode_settings_Update(
                last.correlation,
                crate::generated::SettingsUpdateRequest {
                    updates: vec![update.into_wire()],
                    laneconfiguration: None,
                    trainingmodelcount: None,
                    liveslot: None,
                    livemembershipversion: 0,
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
            capture.expect_empty();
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
                        let image = live_image(&state, 7, false);
                        receive_live_state(&mut app, &state);
                        app.model.requested_upscale = Some(crate::generated::UpscaleRequest {
                            kernel: crate::generated::UpscaleKernel::Default,
                            source: image.frame.clone(),
                            document: image.document.clone(),
                        });
                        app.model
                            .set_foreground_visual(Some(PresentationSourceKind::Upscale));
                        LiveMessage::BeginCrop
                    }
                    ApplicationIntentEndpoint::LiveApplyCrop => {
                        let image = live_image(&state, 8, true);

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
                let _ = capture.take_unique_intents(LIVE_SETUP);
                drop(app.on_workspace(route(message.clone())));
                let intent = capture.expect_intent(pending);
                if pending == ApplicationIntentEndpoint::LiveApplyCrop {
                    let crop = LiveCrop {
                        livemembershipversion: 0,
                        routes: vec![],
                        identity: state.capture.identity.clone(),
                        regions: vec![state.capture.defaultcrop.clone()],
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
                match pending {
                    ApplicationIntentEndpoint::LiveStart => {
                        capture.expect_intent(ApplicationIntentEndpoint::PresentationSelect);
                    }
                    ApplicationIntentEndpoint::LiveBeginCropEdit => {
                        capture.expect_intent(ApplicationIntentEndpoint::UpscaleStop);
                    }
                    ApplicationIntentEndpoint::LiveApplyCrop => {}
                    _ => unreachable!(),
                }
                capture.expect_empty();
                drop(app.on_workspace(route(message)));
                capture.expect_empty();
                assert!(app.model.live_stop_available());
                if rebase {
                    app.rebase_page(FeatureId::Train);
                } else {
                    drop(app.transition_page(FeatureId::Train));
                }
                let cancel = capture.expect_intent(ApplicationIntentEndpoint::LiveCancelCropEdit);
                if rebase {
                    capture.expect_empty();
                } else {
                    let _ =
                        capture.take_unique_intents([ApplicationIntentEndpoint::SettingsUpdate]);
                }
                app.rebase_page(FeatureId::Live);
                drop(app.on_workspace(route(LiveMessage::StopRequested)));
                let stop = capture.expect_intent(ApplicationIntentEndpoint::LiveStop);
                capture.expect_empty();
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
        let state = screen_editing();
        let preview = live_image(&state, 6, true);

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
        let _ = old_capture.take_unique_intents(LIVE_SETUP);
        drop(app.on_workspace(crop_message(CropEdit::Width("311".into()))));
        drop(app.on_workspace(crop_message(CropEdit::Apply)));
        let old = old_capture.expect_intent(ApplicationIntentEndpoint::LiveApplyCrop);
        let mut draft = state.capture.committed.clone();
        draft.width = 311;
        assert_eq!(
            old,
            crate::generated::encode_live_ApplyCrop(
                old.correlation,
                LiveCrop {
                    livemembershipversion: 0,
                    routes: vec![],
                    identity: identity.clone(),
                    regions: vec![draft],
                }
            )
            .record
        );

        drop(app.on_transport(TransportEvent::Disconnected("peer replaced".into())));
        assert_eq!(app.model.pending_intent(old.correlation), None);
        assert!(crate::presentation_surface::matches_drawn_preview(
            first_surface,
            &preview
        ));
        drop(first_read);
        let (outbound, _receiver) = futures_channel::mpsc::channel(8);
        let replacement = Connection::new(outbound);
        replacement.bind_input_epoch(2).unwrap();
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
        let crate::generated::ClientRecord::Intent(intent) =
            crate::generated::ClientRecord::decode(&sent[0]).unwrap()
        else {
            panic!("expected replacement crop intent");
        };
        let correlation = intent.correlation;
        assert_ne!(correlation, old.correlation);
        let committed = LiveCrop {
            livemembershipversion: 0,
            routes: vec![],
            identity,
            regions: vec![state.capture.committed],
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
        let start = capture.expect_intent(ApplicationIntentEndpoint::LiveStart);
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
        let stop = capture.expect_intent(ApplicationIntentEndpoint::LiveStop);
        assert!(app.model.primary_action_active(FeatureId::Live));
        assert!(!app.model.live_stop_available());
        drop(app.on_live(crate::view::live::Outcome::StopRequested));
        capture.expect_empty();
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
                capture.expect_empty();
                if let Some(pending) = pending {
                    app.model.abandon_intent(pending);
                }
                app.model.connection = crate::view_model::ConnectionState::Connected;
                app.dispatch_viewer_desired();
                capture.expect_empty();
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
            capture.expect_empty();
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
            let navigation = capture.expect_intent(endpoint);
            let expected = match &message {
                Sample::Select(identity) => crate::generated::encode_validation_SelectSample(
                    navigation.correlation,
                    identity.clone(),
                ),
                _ => crate::generated::encode_validation_CloseDetail(navigation.correlation),
            };
            assert_eq!(navigation, expected.record);
            capture.expect_intent(ApplicationIntentEndpoint::UpscaleStop);
            assert!(app.model.requested_upscale.is_none());
            assert!(app.model.sent_upscale.is_none());
            assert_eq!(
                app.model.foreground_visual(),
                Some(crate::generated::PresentationSourceKind::Validation)
            );
            assert!(!app.presentation.stop_requested);
            drop(app.on_validate(crate::view::validate::Outcome::Sample(message)));
            assert!(app.model.notices.is_empty());
            capture.expect_empty();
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
        capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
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
        let intent = capture.expect_intent(ApplicationIntentEndpoint::FileDialogOpen);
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
        capture.expect_empty();
    }

    fn settle_train_profile(app: &mut App) {
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        settings.revision += 1;
        let profile = &settings.learningprofiles.profiles[0];
        let train = &mut settings.settingsstate.workflows.train;
        train.learningprofile = profile.key.clone();
        train.modelsource = crate::generated::ModelSelectionSource::Canonical;
        train.modelinput = crate::generated::ModelArtifactInputKind::Weights;
        train.request.fromscratch = false;
        train.request.resumepath.clear();
        train.request.weightspath.clear();
        train.request.presetname = profile.presetname.to_string();
        train.request.resolution = crate::studio::Weights::preset_entry(&profile.presetname)
            .unwrap()
            .resolution as i32;
        train.output.automatic = true;
        train.output.directory = "./output/train".into();
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
    }

    #[test]
    fn automatic_train_profile_waits_for_explicit_start_on_selection_and_bootstrap() {
        for bootstrap in [false, true] {
            let (mut app, mut capture) = start_app();
            if bootstrap {
                app.model.workflow.output = Default::default();
            } else {
                app.advance_start();
                app.model.workflow.output.select_saved("/saved/old".into());
            }
            settle_train_profile(&mut app);
            assert!(app.model.workflow.output.saved().is_none());
            assert!(app.model.workflow.pending_start.is_none());
            capture.expect_empty();
            app.request_start(FeatureId::Train);
            let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
            let prepared =
                accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
            app.model.reduce_reply(
                select.correlation,
                Ok(crate::generated::ApplicationReply::ModelSelect(prepared)),
            );
            app.advance_start();
            capture.expect_intent(ApplicationIntentEndpoint::TrainingStart);
            capture.expect_empty();
        }
    }

    #[test]
    fn folder_selection_loads_history_without_starting_and_ignores_replaced_reply() {
        let (mut app, mut capture) = start_app();
        settle_train_profile(&mut app);
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        let directory = settings
            .settingsstate
            .workflows
            .train
            .output
            .directory
            .clone();
        capture.expect_empty();

        use crate::view::train::{Outcome, output::Message as Output};
        let id = crate::generated::constraint_workflowstrainoutputdirectory().stable_field_id;
        drop(app.on_train(Outcome::Output(Output::Browse(id))));
        let dialog = capture.expect_intent(ApplicationIntentEndpoint::FileDialogOpen);
        settle_output_dialog(&mut app, dialog.correlation, Some(&directory));
        app.advance_start();
        capture.expect_empty();
        // The native settings owner settles the unchanged directory as a manual selection.
        settings.revision += 1;
        settings.settingsstate.workflows.train.output.automatic = false;
        app.model
            .project_settings_snapshot(settings.clone())
            .unwrap();
        app.settings.install(&settings);
        app.advance_start();
        let opened = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
        app.advance_start();
        capture.expect_empty();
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
                    directory,
                    run: None,
                },
            )),
        );
        assert!(app.model.workflow.output.run().is_none());
        app.advance_start();
        capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
        assert!(app.model.workflow.pending_start.is_none());
    }

    #[test]
    fn existing_output_selects_its_session_and_inspects_before_explicit_resume_start() {
        let (mut app, mut capture) = start_app();
        app.advance_start();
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
        let open = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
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
        let update = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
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
        let page = crate::gui_inspector::Snapshot::inspect(
            crate::app::view(&app),
            &crate::test_support::widgets::renderer(),
            iced::Size::new(1500.0, 1100.0),
        );
        assert!(page.texts().any(|line| line == "Inspecting"));
        assert!(!page.texts().any(|line| line == "Model state unavailable"));
        fact.generation += 1;
        fact.path = "/saved/run/session.json".into();
        fact.status = crate::generated::TrainingInspectionStatus::Ready;
        fact.checkpoint = Some(resumable_checkpoint(&fact.path, false));
        app.model.reduce_reply(
            inspection.correlation,
            Ok(crate::generated::ApplicationReply::TrainingInspectCheckpoint(fact)),
        );
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            crate::view_model::ContinuationMode::Resume
        );
        assert!(
            !app.model
                .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
        );
        app.request_model(FeatureId::Train);
        drop(app.on_train(crate::view::train::Outcome::Continuation(
            crate::view_model::ContinuationMode::Transfer,
        )));
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            crate::view_model::ContinuationMode::Resume
        );
        capture.expect_empty();
        assert!(app.model.workflow.pending_start.is_none());
        app.request_start(FeatureId::Train);
        capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
    }

    #[test]
    fn startup_inspects_the_saved_custom_selection_independently_of_older_history() {
        use crate::generated::{ApplicationReply, TrainingInspectionStatus, TrainingOpenedRun};
        let (mut app, mut capture) = start_app();
        let mut snapshot = app.model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        let train = &mut snapshot.settingsstate.workflows.train;
        train.output.automatic = false;
        train.output.directory = "/older".into();
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = "/recent/session.json".into();
        app.model
            .project_settings_snapshot(snapshot.clone())
            .unwrap();
        app.settings.install(&snapshot);
        let (inspection, mut fact) = advance_inspection(&mut app, &mut capture);
        fact.path = "/recent/session.json".into();
        fact.generation += 1;
        fact.status = TrainingInspectionStatus::Running;
        app.model.reduce_reply(
            inspection.correlation,
            Ok(ApplicationReply::TrainingInspectCheckpoint(fact)),
        );
        app.advance_start();
        let open = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
        app.model.reduce_reply(
            open.correlation,
            Ok(ApplicationReply::TrainingOpenRun(TrainingOpenedRun {
                directory: "/older".into(),
                checkpointpath: Some("/older/session.json".into()),
                generation: 1,
                run: None,
                selected: None,
                deployment: None,
            })),
        );
        app.advance_start();
        assert_eq!(
            app.settings
                .draft()
                .unwrap()
                .workflows
                .train
                .request
                .weightspath,
            "/recent/session.json"
        );
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    #[test]
    fn remembered_session_pages_only_matching_history_and_keeps_the_destination() {
        use crate::generated::{ApplicationReply, TrainingInspectionStatus};
        use crate::view::metrics::tests::source_page;
        for (automatic, run, switch_profile) in [
            (true, Some("saved"), false),
            (true, Some("saved"), true),
            (true, Some("replacement"), false),
            (true, None, false),
            (false, Some("saved"), false),
            (false, Some("replacement"), false),
        ] {
            let (mut app, mut capture) = start_app();
            let checkpoint = select_resumable(&mut app);
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            snapshot.revision += 1;
            let train = &mut snapshot.settingsstate.workflows.train;
            train.output.automatic = automatic;
            if switch_profile {
                train.learningprofile = "test".into();
            }
            if automatic {
                train.request.resumepath = checkpoint.path.clone();
                train.output.directory = "/unchanged".into();
            } else {
                // Browse selects the session before Prepare Resume has set its launch path.
                train.request.resumepath.clear();
                train.output.directory = "/saved".into();
            }
            let original = train.clone();
            app.model
                .project_settings_snapshot(snapshot.clone())
                .unwrap();
            app.settings.install(&snapshot);
            app.model.workflow.output = Default::default();
            if switch_profile {
                let mut previous = original.clone();
                previous.learningprofile = "scope".into();
                previous.request.resumepath.clear();
                previous.request.weightspath.clear();
                app.model.workflow.output.synchronize(&previous, None, None);
            }
            app.model.workflow.train_continuation = Default::default();
            let (inspection, mut fact) = advance_inspection(&mut app, &mut capture);
            assert!(app.model.workflow.output.run().is_none());
            fact.path = checkpoint.path.clone();
            fact.generation += 1;
            fact.status = TrainingInspectionStatus::Ready;
            fact.checkpoint = Some(checkpoint.clone());
            app.model.reduce_reply(
                inspection.correlation,
                Ok(ApplicationReply::TrainingInspectCheckpoint(fact)),
            );
            app.advance_start();
            let open = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
            let saved = app.model.workflow.output.saved().unwrap();
            assert_eq!(saved.directory, "/saved");
            assert!(saved.continuation_selected);
            assert!(app.model.workflow.pending_start.is_none());
            let mut opened =
                crate::view_model::test_support::saved_training_run(original.request.clone());
            opened.directory = saved.directory.clone();
            opened.checkpointpath = Some(checkpoint.path.clone());
            if let Some(id) = run {
                opened.run.as_mut().unwrap().runid = id.into();
            } else {
                opened.run = None;
            }
            app.model.reduce_reply(
                open.correlation,
                Ok(ApplicationReply::TrainingOpenRun(opened)),
            );
            app.advance_start();
            assert_eq!(app.settings.draft().unwrap().workflows.train, original);
            assert_eq!(
                app.model.workflow.train_continuation.checkpoint(),
                Some(&checkpoint)
            );
            assert!(app.model.workflow.pending_start.is_none());
            if run == Some("saved") {
                let first = capture.expect_intent(ApplicationIntentEndpoint::TrainingHistory);
                app.request_start(FeatureId::Train);
                assert!(app.model.workflow.pending_start.is_some());
                capture.expect_empty();
                let catalog = source_catalog();
                let mut page = source_page(&catalog, 0);
                page.nextcursor = 100;
                app.model.reduce_reply(
                    first.correlation,
                    Ok(ApplicationReply::TrainingHistory(page)),
                );
                app.workspace.sync_workflows(&mut app.model);
                app.advance_start();
                assert_eq!(
                    app.workspace.train.metrics().retained_run_facts(),
                    (true, 3, Some(100))
                );
                let second = capture.expect_intent(ApplicationIntentEndpoint::TrainingHistory);
                let mut page = source_page(&catalog, 1);
                page.nextcursor = 200;
                app.model.reduce_reply(
                    second.correlation,
                    Ok(ApplicationReply::TrainingHistory(page)),
                );
                app.workspace.sync_workflows(&mut app.model);
                app.advance_start();
                assert_eq!(app.model.workflow.output.page().unwrap().nextcursor, 200);
                assert_training_dashboard(&app, catalog.defaultsource.as_ref().unwrap());
                retry_saved_resume(&mut app, &mut capture, checkpoint, automatic);
            } else {
                assert!(
                    app.model
                        .workflow
                        .output
                        .run()
                        .is_none_or(|opened| opened.run.is_none())
                );
                capture.expect_empty();
                app.request_start(FeatureId::Train);
                capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
            }
            capture.expect_empty();
        }
    }

    fn retry_saved_resume(
        app: &mut App,
        capture: &mut Capture,
        checkpoint: crate::generated::TrainingCheckpointCapability,
        event_first: bool,
    ) {
        use crate::generated::{ApplicationEvent, ApplicationReply, TrainingChanged};
        use crate::view::metrics::tests::source_page;

        let catalog = source_catalog();
        let prior = app.workspace.train.metrics().evaluation_span().unwrap();
        let submit = |app: &mut App, capture: &mut Capture| {
            let prepare = capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
            let mut settings = app.model.settings_snapshot.clone().unwrap();
            settings.revision += 1;
            settings.settingsstate.workflows.train.request.resumepath = checkpoint.path.clone();
            app.model
                .project_settings_snapshot(settings.clone())
                .unwrap();
            app.settings.install(&settings);
            app.model.reduce_reply(
                prepare.correlation,
                Ok(ApplicationReply::TrainingPrepareResume(checkpoint.clone())),
            );
            app.advance_start();
            let resume = capture.expect_intent(ApplicationIntentEndpoint::TrainingResume);
            assert!(app.workspace.train.metrics().visible_plot(None).is_none());
            capture.expect_empty();
            resume
        };
        let rejected = submit(app, capture);
        app.model.reduce_reply(
            rejected.correlation,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Busy,
                detail: "Resume refused".into(),
            }),
        );
        app.workspace.sync_workflows(&mut app.model);
        app.advance_start();
        assert_eq!(app.model.notices.latest().unwrap().detail, "Resume refused");
        assert_eq!(
            app.workspace.train.metrics().retained_run_facts(),
            (true, 3, Some(200))
        );
        assert_training_dashboard(app, catalog.defaultsource.as_ref().unwrap());
        capture.expect_empty();
        app.request_start(FeatureId::Train);
        let resume = submit(app, capture);
        let mut running = app.model.workflow.training.clone().unwrap();
        running.revision += 1;
        running.activity = crate::generated::TrainingActivity::Local;
        running.local.active = true;
        running.local.generationfrontier += 1;
        running.local.terminal.generation = running.local.generationfrontier;
        running.local.terminal.outcome = crate::generated::ComputeOperationOutcome::Running;
        let mut progress = running.clone();
        progress.revision += 1;
        progress.local.progress.sequence = 1;
        let mut sample = source_page(&catalog, 2).records.pop().unwrap();
        sample.attemptid = "resumed".into();
        sample.sequence = 0;
        sample.droppedbefore = 0;
        progress.metrics = Some(sample);
        progress.sources.catalog = catalog;
        for event in [event_first, !event_first] {
            if event {
                app.model
                    .reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
                        snapshot: progress.clone(),
                    }));
            } else {
                app.model.reduce_reply(
                    resume.correlation,
                    Ok(ApplicationReply::TrainingResume(running.clone())),
                );
            }
            app.workspace.sync_workflows(&mut app.model);
            app.advance_start();
            capture.expect_empty();
        }
        let metrics = app.workspace.train.metrics();
        let [first, (last, segment)] = metrics.evaluation_span().unwrap();
        assert_eq!(first, prior[0]);
        assert_eq!(last, 20);
        assert_eq!(segment, prior[1].1);
        assert_eq!(metrics.retained_run_facts(), (false, 0, None));
    }

    #[test]
    fn failed_history_open_only_allows_resume_from_the_inspected_directory() {
        for directory in ["/saved", "/unrelated"] {
            let (mut app, mut capture) = start_app();
            select_resumable(&mut app);
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            snapshot.revision += 1;
            let output = &mut snapshot.settingsstate.workflows.train.output;
            output.automatic = false;
            output.directory = directory.into();
            app.model
                .project_settings_snapshot(snapshot.clone())
                .unwrap();
            app.settings.install(&snapshot);
            app.advance_start();
            let open = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
            app.model.reduce_reply(
                open.correlation,
                Err(crate::protocol::ApplicationError {
                    category: crate::generated::ApplicationErrorCategory::Failed,
                    detail: "Missing metrics.jsonl".into(),
                }),
            );
            app.advance_start();
            app.request_start(FeatureId::Train);
            if directory == "/saved" {
                capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
            } else {
                assert!(app.model.workflow.pending_start.is_none());
            }
            capture.expect_empty();
        }
    }

    #[test]
    fn explicit_start_supersedes_open_and_intermediate_history_without_another_page() {
        for history in [false, true] {
            for resume in [false, true] {
                let (mut app, mut capture) = start_app();
                if resume {
                    select_resumable(&mut app);
                }
                app.advance_start();
                let mut settings = app.model.settings_snapshot.clone().unwrap();
                settings.revision += 1;
                settings.settingsstate.workflows.train.output.automatic = false;
                settings.settingsstate.workflows.train.output.directory = "saved-output".into();
                app.model
                    .project_settings_snapshot(settings.clone())
                    .unwrap();
                app.settings.install(&settings);
                app.advance_start();
                let opened = capture.expect_intent(ApplicationIntentEndpoint::TrainingOpenRun);
                let pending = if history {
                    app.model.reduce_reply(
                        opened.correlation,
                        Ok(crate::generated::ApplicationReply::TrainingOpenRun(
                            crate::view_model::test_support::saved_training_run(
                                settings.settingsstate.workflows.train.request.clone(),
                            ),
                        )),
                    );
                    app.advance_start();
                    let first = capture.expect_intent(ApplicationIntentEndpoint::TrainingHistory);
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
                    capture.expect_intent(ApplicationIntentEndpoint::TrainingHistory)
                } else {
                    assert!(
                        !app.model.compute_start_available(
                            app.settings.draft().unwrap(),
                            FeatureId::Train
                        )
                    );
                    app.request_start(FeatureId::Train);
                    assert!(app.model.workflow.pending_start.is_none());
                    capture.expect_empty();
                    continue;
                };
                assert!(
                    app.model
                        .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
                );
                app.request_start(FeatureId::Train);
                assert!(app.model.workflow.output.saved().is_none());
                assert!(app.model.workflow.pending_start.is_some());
                capture.expect_empty();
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
                capture.expect_intent(if resume {
                    ApplicationIntentEndpoint::TrainingPrepareResume
                } else {
                    ApplicationIntentEndpoint::ModelSelect
                });
                assert!(app.model.workflow.output.saved().is_none());
                capture.expect_empty();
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
            let inspection =
                capture.expect_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint);
            assert!(
                !app.model
                    .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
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
                    .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            assert!(
                !app.model
                    .compute_start_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            app.request_start(FeatureId::Train);
            assert!(app.model.workflow.pending_start.is_none());
            capture.expect_empty();
        }
    }

    #[test]
    fn deliberate_same_path_selection_refreshes_once_without_starting() {
        for failed in [false, true] {
            let (mut app, mut capture) = start_app();
            let path = "/saved/best.pt";
            let checkpoint = select_training_artifact(&mut app, path, true);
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
            capture.expect_empty();
            drop(app.model_artifact_applied(FeatureId::Train, EditSchedule::Debounce(1)));
            let refresh =
                capture.expect_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint);
            assert!(app.model.workflow.pending_start.is_none());
            app.advance_start();
            capture.expect_empty();
            let mut ready = app
                .model
                .workflow
                .training
                .as_ref()
                .unwrap()
                .inspection
                .clone();
            ready.path = path.into();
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
            capture.expect_empty();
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
            capture.expect_empty();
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
            drop(app.model_artifact_applied(FeatureId::Train, EditSchedule::Debounce(1)));
            capture.expect_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint);
            assert!(app.model.workflow.pending_start.is_none());
        }
    }

    #[test]
    fn selection_waits_for_cancelled_restore_and_validate_has_no_continuation_effect() {
        let (mut app, mut capture) = start_app();
        let checkpoint = select_resumable(&mut app);
        drop(app.model_artifact_applied(FeatureId::Validate, EditSchedule::Debounce(1)));
        assert!(!app.model.workflow.train_continuation.refresh_requested);
        assert_eq!(
            app.model.workflow.train_continuation.checkpoint(),
            Some(&checkpoint)
        );
        capture.expect_empty();
        app.request_start(FeatureId::Train);
        let restore = capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
        drop(app.model_artifact_applied(FeatureId::Train, EditSchedule::Debounce(1)));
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
        capture.expect_empty();
        app.model.reduce_reply(
            restore.correlation,
            Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                checkpoint,
            )),
        );
        app.advance_start();
        capture.expect_intent(ApplicationIntentEndpoint::TrainingInspectCheckpoint);
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    #[test]
    fn unrequested_resume_reply_never_creates_start() {
        let (mut app, mut capture) = start_app();
        use crate::generated::TrainingApplicationProjection;
        app.model
            .project_training_reply(
                71,
                crate::generated::TrainingApplicationReply::PrepareResume(resumable_checkpoint(
                    "/saved/full.pt",
                    true,
                )),
            )
            .unwrap();
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    fn select_resumable(app: &mut App) -> crate::generated::TrainingCheckpointCapability {
        select_training_artifact(app, "/saved/session.json", false)
    }

    fn resumable_checkpoint(
        path: &str,
        transferable: bool,
    ) -> crate::generated::TrainingCheckpointCapability {
        crate::generated::TrainingCheckpointCapability {
            resumeerror: String::new(),
            encoderpretraining: None,
            path: path.into(),
            resumable: true,
            transferable,
            sessionid: "saved".into(),
        }
    }

    fn select_training_artifact(
        app: &mut App,
        path: &str,
        transferable: bool,
    ) -> crate::generated::TrainingCheckpointCapability {
        // These fixtures select a model after the initial Output has settled.
        app.advance_start();
        let mut snapshot = app.model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        let train = &mut snapshot.settingsstate.workflows.train;
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = path.into();
        let checkpoint = resumable_checkpoint("/saved/session.json", transferable);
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
        let mut checkpoint = select_training_artifact(&mut app, "/external.pt", true);
        checkpoint.path = "/external.pt".into();
        checkpoint.resumable = false;
        checkpoint.sessionid.clear();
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
        capture.expect_empty();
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
        assert!(
            app.model
                .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
        );
        capture.expect_empty();
        app.request_start(FeatureId::Train);
        capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        assert!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .inputs
                .resume_checkpoint()
                .is_none()
        );
    }

    #[test]
    fn published_session_invalidates_an_older_inspection_at_the_same_path() {
        use crate::generated::TrainingApplicationProjection;
        let (mut app, mut capture) = start_app();
        select_resumable(&mut app);
        let mut training = app.model.workflow.training.clone().unwrap();
        training.revision += 1;
        training.inspection.generation += 1;
        app.model.project_training_snapshot(training).unwrap();
        app.request_start(FeatureId::Train);
        assert!(app.model.workflow.pending_start.is_none());
        let _ = advance_inspection(&mut app, &mut capture);
        capture.expect_empty();
    }

    #[test]
    fn transfer_requires_a_current_weights_inspection_even_after_the_start_was_queued() {
        use crate::view_model::{CheckpointCapability, ContinuationMode};
        let (mut app, mut capture) = start_app();
        select_training_artifact(&mut app, "/saved/best.pt", true);
        drop(app.on_train(crate::view::train::Outcome::Continuation(
            ContinuationMode::Transfer,
        )));
        assert_eq!(
            app.model.workflow.train_continuation.mode,
            ContinuationMode::Transfer
        );
        app.model.model_snapshot.as_mut().unwrap().active = true;
        app.request_start(FeatureId::Train);
        assert!(app.model.workflow.pending_start.is_some());
        app.model.workflow.train_continuation.capability = CheckpointCapability::Failed;
        app.model.model_snapshot.as_mut().unwrap().active = false;
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    #[test]
    fn explicit_resume_waits_for_restore_reply_and_settings_before_launch() {
        let renderer = crate::test_support::widgets::renderer();
        for (event_first, scratch_origin) in
            [(false, false), (true, false), (false, true), (true, true)]
        {
            let (mut app, mut capture) = start_app();
            let mut checkpoint = if event_first {
                select_training_artifact(&mut app, "/saved/selected.pt", true)
            } else {
                select_resumable(&mut app)
            };
            if !event_first && scratch_origin {
                // After settlement both paths already match before preparation.
                let mut saved = app.model.settings_snapshot.clone().unwrap();
                saved.revision += 1;
                saved.settingsstate.workflows.train.request.resumepath = checkpoint.path.clone();
                app.model.project_settings_snapshot(saved.clone()).unwrap();
                app.settings.install(&saved);
            }
            if scratch_origin {
                // Deliberately synthetic historical lineage: Resume must retain
                // the native record without consulting today's source catalog.
                checkpoint.encoderpretraining = Some(encoder_pretraining());
                app.model.workflow.train_continuation.capability =
                    crate::view_model::CheckpointCapability::Ready(checkpoint.clone());
            }
            let lineage = checkpoint.encoderpretraining.clone();
            let notice = format!("Resume uses the latest saved session: {}", checkpoint.path);
            app.request_start(FeatureId::Train);
            checkpoint.transferable = false;
            let restore = capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            snapshot.revision += 1;
            let train = &mut snapshot.settingsstate.workflows.train;
            train.request.resumepath = checkpoint.path.clone();
            train.request.weightspath = checkpoint.path.clone();
            train.usecompileddirectorydefaults = false;
            train.request.traincompiledpath = "/restored/train.bin".into();
            train.request.valcompiledpath = "/restored/val.bin".into();
            if event_first {
                app.model
                    .project_settings_snapshot(snapshot.clone())
                    .unwrap();
                app.settings.install(&snapshot);
                app.advance_start();
                capture.expect_empty();
            }
            app.model.reduce_reply(
                restore.correlation,
                Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                    checkpoint,
                )),
            );
            if !event_first {
                app.advance_start();
                capture.expect_empty();
                app.model
                    .project_settings_snapshot(snapshot.clone())
                    .unwrap();
                app.settings.install(&snapshot);
            }
            app.advance_start();
            capture.expect_intent(ApplicationIntentEndpoint::TrainingResume);
            assert!(
                !app.model
                    .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            assert!(
                !app.settings
                    .draft()
                    .unwrap()
                    .workflows
                    .train
                    .request
                    .fromscratch
            );
            let restored = app.model.workflow.train_continuation.checkpoint().unwrap();
            assert_eq!(restored.sessionid, "saved");
            assert!(!restored.transferable);
            assert_eq!(restored.encoderpretraining, lineage);
            assert_eq!(
                app.model.workflow.train_continuation.mode,
                crate::view_model::ContinuationMode::Resume
            );
            assert!(app.model.workflow.pending_start.is_none());
            let page = crate::gui_inspector::Snapshot::inspect(
                crate::app::view(&app),
                &renderer,
                iced::Size::new(1500.0, 1100.0),
            );
            assert!(page.texts().any(|line| line == "Session ready"));
            assert!(!page.texts().any(|line| line == "Model state unavailable"));
            let mut lines = page.texts();
            assert!(lines.any(|line| line == notice), "missing {notice}");
            if let Some(source) = &lineage {
                for expected in expected_lineage(source) {
                    assert_eq!(lines.next(), Some(expected.as_str()));
                }
            }
            assert!(!lines.any(|line| line.starts_with("Base encoder:")));
            capture.expect_empty();
        }
    }

    #[test]
    fn mode_change_cancels_unstarted_resume_even_when_restore_reply_arrives_late() {
        for change_mode in [true, false] {
            let (mut app, mut capture) = start_app();
            let mut checkpoint = select_training_artifact(&mut app, "/saved/best.pt", true);
            let source = populate_training_dashboard(&mut app);
            assert!(
                app.model
                    .model_selection_available(app.settings.draft().unwrap(), FeatureId::Train)
            );
            app.request_start(FeatureId::Train);
            assert!(app.workspace.train.metrics().visible_plot(None).is_none());
            let restore = capture.expect_intent(ApplicationIntentEndpoint::TrainingPrepareResume);
            if change_mode {
                drop(app.on_train(crate::view::train::Outcome::Continuation(
                    crate::view_model::ContinuationMode::Transfer,
                )));
            } else {
                checkpoint.path = "/older/session.json".into();
            }
            checkpoint.transferable = false;
            app.model.reduce_reply(
                restore.correlation,
                Ok(crate::generated::ApplicationReply::TrainingPrepareResume(
                    checkpoint,
                )),
            );
            app.advance_start();
            assert!(app.model.workflow.pending_start.is_none());
            assert_training_dashboard(&app, &source);
            capture.expect_empty();
        }
    }

    #[test]
    fn start_prepares_once_and_waits_for_event_before_reply_to_settle() {
        let (mut app, mut capture) = start_app();
        let source = populate_training_dashboard(&mut app);
        app.request_start(FeatureId::Train);
        let prepare = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        app.request_start(FeatureId::Train);
        capture.expect_empty();
        let accepted =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        app.model
            .reduce_event(crate::generated::ApplicationEvent::ModelModelChanged(
                crate::generated::ModelChanged {
                    snapshot: accepted.clone(),
                },
            ));
        app.advance_start();
        capture.expect_empty();
        app.model.reduce_reply(
            prepare.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
        );
        app.advance_start();
        let start = capture.expect_intent(ApplicationIntentEndpoint::TrainingStart);
        app.advance_start();
        app.request_start(FeatureId::Train);
        assert!(app.workspace.train.metrics().visible_plot(None).is_none());
        capture.expect_empty();
        app.model.reduce_reply(
            start.correlation,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Busy,
                detail: "Training already occupied".into(),
            }),
        );
        app.advance_start();
        assert_training_dashboard(&app, &source);
        assert_eq!(
            app.model.notices.latest().unwrap().detail,
            "Training already occupied"
        );
        capture.expect_empty();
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
        assert_eq!(
            app.settings.state().debounce.pending(),
            Some((generation, 450))
        );
        let mut saved = app.model.settings_snapshot.clone().unwrap();
        saved.revision += 1;
        saved.settingsstate = app.settings.draft().unwrap().clone();
        app.request_start(FeatureId::Train);
        assert!(app.settings.state().debounce.pending().is_none());
        drop(app.on_settings(crate::view::settings::Message::DebounceElapsed(generation)));
        let settings = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
        app.model.settings_snapshot = Some(saved.clone());
        app.advance_start();
        capture.expect_empty();
        app.model.reduce_reply(
            settings.correlation,
            Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
        );
        app.settle_settings_reply(ApplicationIntentEndpoint::SettingsUpdate, true, false);
        app.advance_start();
        capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        capture.expect_empty();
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
                        capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate),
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
                    capture.expect_empty();
                    let mut saved = app.model.settings_snapshot.clone().unwrap();
                    saved.revision += 1;
                    saved.settingsstate = state;
                    app.model.project_settings_snapshot(saved.clone()).unwrap();
                    app.advance_start();
                    capture.expect_empty();
                    app.model.reduce_reply(
                        intent.correlation,
                        Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
                    );
                    app.settle_settings_reply(
                        ApplicationIntentEndpoint::SettingsUpdate,
                        true,
                        false,
                    );
                }
                let update = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
                let mut saved = app.model.settings_snapshot.clone().unwrap();
                saved.revision += 1;
                saved.settingsstate = expected;
                app.model.project_settings_snapshot(saved.clone()).unwrap();
                app.settings.install(&saved);
                app.advance_start();
                assert!(app.settings.state().update_in_flight());
                let select = settle_start_settings(&mut app, &mut capture, update, saved);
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
                capture.expect_intent(endpoint);
                assert!(!app.model.execution_edit_submission_available(feature));
                assert!(!app.settings.has_local_edits());
                capture.expect_empty();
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
            capture.expect_empty();
            assert!(!app.settings.state().update_in_flight());
            app.model.abandon_intent(history);
            app.advance_start();
            capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
            assert!(app.settings.state().update_in_flight());
            capture.expect_empty();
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
                capture.expect_empty();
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
                    capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
                    assert!(app.settings.state().update_in_flight());
                    assert!(!app.settings.state().has_deferred_flush());
                } else {
                    assert!(!app.settings.state().update_in_flight());
                }
                capture.expect_empty();
                drop(app.on_transport(TransportEvent::IntentReply(reply)));
                capture.expect_empty();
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
                let intent = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
                let mut saved = app.model.settings_snapshot.clone().unwrap();
                saved.revision += 1;
                saved.settingsstate = app.settings.draft().unwrap().clone();
                if disconnect {
                    drop(app.on_transport(TransportEvent::Disconnected("peer lost".into())));
                    assert!(!app.settings.has_local_edits());
                } else {
                    assert!(!app.request_compute_stop(feature));
                    app.model.reduce_reply(
                        intent.correlation,
                        Ok(crate::generated::ApplicationReply::SettingsUpdate(saved)),
                    );
                    app.settle_settings_reply(
                        ApplicationIntentEndpoint::SettingsUpdate,
                        true,
                        false,
                    );
                }
                app.advance_start();
                assert!(app.model.workflow.pending_start.is_none());
                if disconnect {
                    capture.expect_closed();
                } else {
                    capture.expect_empty();
                }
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
        let expected = app.workspace.validate.capture_preview(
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
        let update = capture.expect_intent(ApplicationIntentEndpoint::SettingsUpdate);
        // Local label interaction stays live while the accepted Start waits.
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::Samples(
                crate::view::validate::samples::Message::Labels(true, false),
            ),
        )));
        app.model.settings_snapshot = Some(saved.clone());
        app.advance_start();
        let select = settle_start_settings(&mut app, &mut capture, update, saved);
        let active = active_preparation(&app, FeatureId::Validate);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(active)),
        );
        app.advance_start();
        capture.expect_empty();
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
        let start = capture.expect_intent(ApplicationIntentEndpoint::ValidationStart);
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
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        let pending = app.model.workflow.pending_start.as_ref().unwrap();
        assert!(
            matches!(&pending.inputs, StartInputs::Train { settings, .. } if settings.request.fromscratch)
        );
        assert!(pending.inputs.resume_checkpoint().is_none());
        capture.expect_empty();
        let prepared =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        assert!(prepared.selection.key.fromscratch);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(prepared)),
        );
        app.advance_start();
        capture.expect_intent(ApplicationIntentEndpoint::TrainingStart);
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    #[test]
    fn scratch_edit_cancels_owned_preparation_and_discards_late_pretrained_completion() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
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
                crate::view::train::Message::Continuation(
                    crate::studio::train::Action::ContinuationFromScratch(true),
                ),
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
        let [start, _, _] = capture.take_unique_intents([
            ApplicationIntentEndpoint::TrainingStart,
            ApplicationIntentEndpoint::ModelStop,
            ApplicationIntentEndpoint::SettingsUpdate,
        ]);
        assert!(start.is_none());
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
                    crate::view::train::Message::Continuation(
                        crate::studio::train::Action::ContinuationFromScratch(checked),
                    ),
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
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            for stop_before_reply in [true, false] {
                let (mut app, mut capture) = start_app();
                app.workspace.select(feature);
                app.request_start(feature);
                let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
                let active = active_preparation(&app, feature);
                if stop_before_reply {
                    assert!(!app.request_compute_stop(feature));
                    assert!(!app.request_compute_stop(feature));
                    app.advance_start();
                    capture.expect_empty();
                }
                app.model.reduce_reply(
                    select.correlation,
                    Ok(crate::generated::ApplicationReply::ModelSelect(
                        active.clone(),
                    )),
                );
                app.advance_start();
                if !stop_before_reply {
                    capture.expect_empty();
                    assert!(!app.request_compute_stop(feature));
                }
                let stop = capture.expect_intent(ApplicationIntentEndpoint::ModelStop);
                assert!(!app.request_compute_stop(feature));
                app.advance_start();
                app.request_start(feature);
                capture.expect_empty();
                let mut stopping = active.clone();
                stopping.terminal.outcome =
                    crate::generated::ModelSelectionOutcome::CancellationRequested;
                let mut terminal = active;
                terminal.active = false;
                terminal.terminal.outcome = crate::generated::ModelSelectionOutcome::Cancelled;
                if stop_before_reply {
                    model_event(&mut app, terminal.clone());
                    assert!(!app.request_compute_stop(feature));
                    assert!(app.model.workflow.pending_start.is_some());
                    capture.expect_empty();
                }
                app.model.reduce_reply(
                    stop.correlation,
                    Ok(crate::generated::ApplicationReply::ModelStop(stopping)),
                );
                app.advance_start();
                assert!(!app.request_compute_stop(feature));
                capture.expect_empty();
                if !stop_before_reply {
                    model_event(&mut app, terminal);
                }
                assert!(app.model.workflow.pending_start.is_none());
                capture.expect_empty();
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
            let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
            let active = active_preparation(&app, FeatureId::Train);
            assert!(!app.request_compute_stop(FeatureId::Train));
            let mut terminal = active.clone();
            terminal.active = false;
            terminal.terminal.outcome = outcome;
            model_event(&mut app, terminal);
            assert!(!app.request_compute_stop(FeatureId::Train));
            capture.expect_empty();
            app.model.reduce_reply(
                select.correlation,
                Ok(crate::generated::ApplicationReply::ModelSelect(active)),
            );
            app.advance_start();
            assert!(app.model.workflow.pending_start.is_none());
            capture.expect_empty();
        }
    }

    #[test]
    fn stop_does_not_cancel_a_preexisting_independent_model_select() {
        let (mut app, mut capture) = start_app();
        app.request_model(FeatureId::Train);
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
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
        assert!(!app.request_compute_stop(FeatureId::Train));
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
        let accepted =
            accepted_model_for(&app.model, app.settings.draft().unwrap(), FeatureId::Train);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
        );
        app.advance_start();
        capture.expect_empty();
    }

    #[test]
    fn cancellation_never_stops_a_newer_model_generation() {
        let (mut app, mut capture) = start_app();
        app.request_start(FeatureId::Train);
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        let owned = active_preparation(&app, FeatureId::Train);
        assert!(!app.request_compute_stop(FeatureId::Train));
        let mut unrelated = owned.clone();
        unrelated.generation += 1;
        model_event(&mut app, unrelated);
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(owned)),
        );
        app.advance_start();
        assert!(app.model.workflow.pending_start.is_none());
        capture.expect_empty();
    }

    #[test]
    fn rejected_owned_select_retires_cancellation_without_stopping_other_work() {
        let (mut app, mut capture) = start_app();
        let source = populate_training_dashboard(&mut app);
        app.request_start(FeatureId::Train);
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        assert!(
            app.workspace
                .train
                .metrics()
                .retained_source_facts()
                .is_none()
        );
        assert!(!app.request_compute_stop(FeatureId::Train));
        assert_training_dashboard(&app, &source);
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
        assert_training_dashboard(&app, &source);
        capture.expect_empty();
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
            let source = populate_training_dashboard(&mut app);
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
                    let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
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
                assert!(!app.request_compute_stop(FeatureId::Train));
            } else {
                app.request_start(FeatureId::Train);
            }
            assert!(app.model.workflow.pending_start.is_none());
            assert!(!app.model.has_pending(endpoint));
            assert_training_dashboard(&app, &source);
            assert_eq!(
                app.model.notices.latest().unwrap().detail,
                "browser connection is not ready"
            );
            app.advance_start();
            capture.expect_empty();
        }
    }

    #[test]
    fn input_edits_keep_owned_cancellation_until_select_settles() {
        let (mut app, mut capture) = start_app();
        let source = populate_training_dashboard(&mut app);
        app.request_start(FeatureId::Train);
        let select = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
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
        capture.expect_empty();
        app.model.reduce_reply(
            select.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(active)),
        );
        app.advance_start();
        assert_training_dashboard(&app, &source);
        capture.expect_intent(ApplicationIntentEndpoint::ModelStop);
        capture.expect_empty();
    }

    #[test]
    fn route_and_connection_replacement_retire_unlaunched_work() {
        let (mut app, mut capture) = start_app();
        let source = populate_training_dashboard(&mut app);
        app.request_start(FeatureId::Train);
        capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        app.workspace.select(FeatureId::Predict);
        app.advance_start();
        assert_training_dashboard(&app, &source);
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
        capture.expect_empty();
        app.model.peer_connected();
        assert!(app.model.workflow.pending_start.is_none());
    }
}
