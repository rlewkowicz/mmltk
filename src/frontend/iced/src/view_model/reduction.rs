use super::*;

/// Describes how an incoming observation compares with installed model state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Observation {
    /// Identifies new state accepted by the reducer.
    Installed,
    /// Marks an equivalent observation of the current state.
    Current,
    /// Indicates data superseded by an already installed observation.
    Stale,
}

impl ApplicationModel {
    /// Retire previous peer work and wait for a full bootstrap from the new connection.
    pub fn peer_connected(&mut self) {
        self.clear_peer_state();
        self.connection = ConnectionState::AwaitingBootstrap;
    }

    /// Clear peer work, enter reconnection and report the protocol or transport cause.
    pub fn peer_disconnected(&mut self, error: UiError) {
        self.clear_peer_state();
        self.connection = ConnectionState::Reconnecting;
        let origin = if error.kind == UiErrorKind::Protocol {
            super::notices::Origin::Protocol
        } else {
            super::notices::Origin::Transport
        };
        self.report_error(origin, error);
    }

    /// Discard peer-owned requests and preparation that can no longer receive a reply.
    pub fn clear_peer_state(&mut self) {
        self.pending.clear();
        self.system_info = None;
        // Replies from the departed peer are retired with their correlations.
        // A cancelled preparation cannot wait for one to arrive after reconnect.
        self.workflow.pending_start = None;
        self.waiting_live_telemetry = None;
        self.explore.reset_transport();
        self.sent_upscale = None;
        self.dialog_context = None;
        self.presentation_model.clear_sent();
    }

    /// Check schema and snapshot completeness before atomically replacing the connected model.
    pub fn install_bootstrap(
        &mut self,
        fingerprint: [u64; 2],
        snapshots: Vec<ApplicationSnapshot>,
    ) -> Result<(), UiError> {
        if fingerprint != crate::generated::SCHEMA_FINGERPRINT {
            return Err(UiError::protocol("application schema fingerprint mismatch"));
        }
        if !crate::generated::application_bootstrap_complete(&snapshots) {
            return Err(UiError::protocol(
                "bootstrap does not contain every generated application snapshot exactly once",
            ));
        }
        let mut replacement = Self {
            window_width: self.window_width,
            window_height: self.window_height,
            scale_factor: self.scale_factor,
            next_correlation: self.next_correlation,
            settled_replies: self.settled_replies.clone(),
            notices: self.notices.clone(),
            annotation: self.annotation.bootstrap_baseline(),
            presentation_model: self.presentation_model.clone(),
            requested_upscale: self.requested_upscale.clone(),
            connection: ConnectionState::AwaitingBootstrap,
            ..Self::default()
        };
        replacement.notices.begin_bootstrap();
        for snapshot in snapshots {
            replacement.install_snapshot(snapshot)?;
        }
        replacement.notices.end_bootstrap();
        replacement
            .notices
            .clear_condition(super::notices::Origin::Transport);
        replacement
            .notices
            .clear_condition(super::notices::Origin::Protocol);
        replacement.connection = ConnectionState::Connected;
        *self = replacement;
        Ok(())
    }

    /// Resolve a reply against a pending request and return any required presentation refresh.
    pub fn reduce_reply(
        &mut self,
        correlation: u64,
        result: Result<ApplicationReply, ApplicationError>,
    ) -> Option<PresentationSourceIdentity> {
        let accepted = self.pending_receipt(correlation)?;
        self.settle_reply(accepted, result)
    }

    /// Reconcile launch preparation and route accepted outcomes while suppressing superseded
    /// failures.
    pub(crate) fn settle_reply(
        &mut self,
        accepted: AcceptedIntent,
        result: Result<ApplicationReply, ApplicationError>,
    ) -> Option<PresentationSourceIdentity> {
        let AcceptedIntent {
            correlation,
            endpoint: context,
        } = accepted;
        self.workflow.settle_start_model_reply(correlation, &result);
        match result {
            Err(error) => {
                let current_failure = match context {
                    // Background catalog reads can expire while a new model or
                    // held sample installs its own independently paged catalog.
                    ApplicationIntentEndpoint::LiveReadCatalog => {
                        error.category != crate::generated::ApplicationErrorCategory::Busy
                    }
                    ApplicationIntentEndpoint::TrainingOpenRun
                    | ApplicationIntentEndpoint::TrainingHistory => {
                        self.workflow.output.fail(correlation)
                    }
                    ApplicationIntentEndpoint::TrainingInspectCheckpoint => {
                        self.workflow.train_continuation.fail(correlation)
                    }
                    ApplicationIntentEndpoint::UpscaleStart => {
                        self.requested_upscale == self.sent_upscale
                    }
                    _ => true,
                };
                if context == ApplicationIntentEndpoint::UpscaleStart {
                    if current_failure {
                        let source_kind = self.viewer_native_kind();
                        self.requested_upscale = None;
                        if self.presentation_model.foreground()
                            == Some(PresentationSourceKind::Upscale)
                        {
                            self.set_foreground_visual(Some(source_kind));
                        }
                    }
                    self.sent_upscale = None;
                }
                if matches!(context, ApplicationIntentEndpoint::FileDialogOpen) {
                    self.clear_pending_dialog_context(correlation);
                }
                if current_failure {
                    self.notices.occurrence(context, correlation, error.into());
                }
            }
            Ok(reply) => {
                if crate::generated::application_reply_endpoint(&reply) != context {
                    if matches!(
                        context,
                        ApplicationIntentEndpoint::FileDialogOpen
                            | ApplicationIntentEndpoint::FileDialogStop
                    ) {
                        self.clear_pending_dialog_context(correlation);
                    }
                    self.report_error(
                        crate::view_model::notices::Origin::Protocol,
                        UiError::protocol("IntentReply kind did not match its pending endpoint"),
                    );
                } else {
                    let result =
                        crate::generated::dispatch_application_reply(self, correlation, reply);
                    self.report_projection(result);
                }
            }
        }
        self.pending.remove(&correlation);
        self.presentation_refresh()
    }

    /// Dispatch a native event, report projection errors and return any presentation refresh.
    pub fn reduce_event(&mut self, event: ApplicationEvent) -> Option<PresentationSourceIdentity> {
        let result = crate::generated::dispatch_application_event(self, event);
        self.report_projection(result);
        self.presentation_refresh()
    }

    /// Merge settings by revision and refresh conditions derived from accepted preferences.
    pub(super) fn install_settings_snapshot(
        &mut self,
        snapshot: SettingsUiState,
    ) -> Result<Observation, UiError> {
        let observation = merge_observation(
            &mut self.settings_snapshot,
            snapshot,
            |value| value.revision,
            "Settings",
        )?;
        if observation == Observation::Installed {
            self.observe_settings_notices();
        }
        Ok(observation)
    }

    /// Dispatch one typed application snapshot to its generated projection owner.
    pub(super) fn install_snapshot(
        &mut self,
        snapshot: ApplicationSnapshot,
    ) -> Result<(), UiError> {
        crate::generated::dispatch_application_snapshot(self, snapshot)
    }

    /// Turn a projection failure into a visible protocol diagnostic.
    pub(super) fn report_projection(&mut self, result: Result<(), UiError>) {
        if let Err(error) = result {
            self.report_error(notices::Origin::Protocol, error);
        }
    }

    /// Reconcile the full prediction image with retained progress and update related notices.
    pub(super) fn install_predict_snapshot(
        &mut self,
        snapshot: PredictSnapshot,
    ) -> Result<Observation, UiError> {
        let observation = merge_predict_snapshot(
            &mut self.predict_snapshot,
            &mut self.predict_full_progress,
            snapshot,
        )?;
        if observation != Observation::Stale {
            self.observe_predict();
        }
        Ok(observation)
    }

    /// Merge checkpoint inspection independently before ordering the training snapshot.
    pub(super) fn install_training_snapshot(
        &mut self,
        mut snapshot: crate::generated::TrainingSnapshot,
    ) -> Result<Observation, UiError> {
        if let Some(current) = self.workflow.training.as_mut() {
            if snapshot.inspection.generation > current.inspection.generation
                && snapshot.inspection.status == crate::generated::TrainingInspectionStatus::Idle
            {
                self.workflow.train_continuation.refresh_requested = true;
            }
            super::workflow::merge_checkpoint_inspection(
                &mut current.inspection,
                snapshot.inspection.clone(),
            )?;
            snapshot.inspection = current.inspection.clone();
        }
        self.workflow
            .train_continuation
            .observe(snapshot.inspection.clone());
        self.observe_checkpoint(&snapshot.inspection);
        let observation = merge_observation(
            &mut self.workflow.training,
            snapshot,
            |value| value.revision,
            "Training",
        )?;
        if observation != Observation::Stale {
            self.observe_training();
        }
        Ok(observation)
    }

    /// Apply newer training progress to an existing snapshot and reject inconsistent equal
    /// revisions.
    pub(super) fn install_training_progress(
        &mut self,
        progress: crate::generated::TrainingProgress,
    ) -> Result<Observation, UiError> {
        let Some(installed) = self.workflow.training.as_mut() else {
            return Ok(Observation::Stale);
        };
        let observation = compare_revision(
            installed.revision,
            progress.revision,
            || progress.matches_snapshot(installed),
            || UiError::protocol("inconsistent Training progress observation revision"),
        )?;
        if observation != Observation::Installed {
            return Ok(observation);
        }
        progress.apply_into(installed);
        self.observe_training();
        Ok(Observation::Installed)
    }

    /// Advance compile progress only when an installed dataset accepts the operation ordering.
    pub(super) fn install_dataset_progress(
        &mut self,
        snapshot: crate::generated::ArtifactCompileState,
    ) -> Result<Observation, UiError> {
        let Some(dataset) = self.workflow.dataset.as_mut() else {
            return Ok(Observation::Stale);
        };
        let observation = compare_dataset_compile(
            &crate::generated::ArtifactCompileState::from(&*dataset),
            &snapshot,
        )?;
        if observation == Observation::Installed {
            snapshot.apply_into(dataset);
        }
        Ok(observation)
    }

    /// Merge compile and inspection state and observe dataset notices for accepted snapshots.
    pub(super) fn install_dataset_snapshot(
        &mut self,
        snapshot: crate::generated::ArtifactUiState,
    ) -> Result<Observation, UiError> {
        let observation = merge_dataset_state(&mut self.workflow.dataset, snapshot)?;
        if observation != Observation::Stale {
            self.observe_dataset();
        }
        Ok(observation)
    }

    /// Reconcile dataset selection and retained viewer actions while preserving the chosen upscale
    /// kernel.
    pub(super) fn install_explore_snapshot(
        &mut self,
        snapshot: crate::generated::ExploreSnapshot,
    ) -> Result<Observation, UiError> {
        let previous_selection = self
            .explore
            .snapshot
            .as_ref()
            .map(|previous| (previous.dataset.identity, previous.selectedimage));
        let selection_changed = previous_selection.is_some_and(|(dataset, image)| {
            dataset != snapshot.dataset.identity || image != snapshot.selectedimage
        });
        let overlay_changed = self
            .explore
            .snapshot
            .as_ref()
            .is_some_and(|previous| !previous.overlay.same_pixels(&snapshot.overlay));
        let observation = merge_explore_snapshot(&mut self.explore.snapshot, snapshot)?;
        self.observe_explore();
        if observation == Observation::Installed {
            let snapshot = self.explore.snapshot.as_ref().expect("installed snapshot");
            self.presentation_model
                .reconcile_explore_annotation(snapshot, previous_selection);
            if self.requested_upscale.as_ref().is_some_and(|request| {
                request.source.source.kind == PresentationSourceKind::Explore
            }) {
                let leaving =
                    selection_changed || snapshot.mode != crate::generated::ExploreMode::Detail;
                if leaving {
                    self.requested_upscale = None;
                    self.sent_upscale = None;
                }
                // Reacquire the selected sample with its new semantics. Keeping the request
                // lets viewer reconciliation reuse the chosen kernel on the next draw.
                if (leaving || overlay_changed)
                    && self.presentation_model.foreground() == Some(PresentationSourceKind::Upscale)
                {
                    self.set_foreground_visual(Some(PresentationSourceKind::Explore));
                }
            }
        }
        Ok(observation)
    }
}

/// Install the first value or merge by revision against the existing value.
pub(super) fn merge_observation<T: PartialEq>(
    target: &mut Option<T>,
    incoming: T,
    revision: impl Fn(&T) -> u64,
    family: &'static str,
) -> Result<Observation, UiError> {
    let Some(installed) = target.as_mut() else {
        *target = Some(incoming);
        return Ok(Observation::Installed);
    };
    merge_record(installed, incoming, revision, family)
}

/// Replace only a newer record and reject different payloads at the same revision.
pub(super) fn merge_record<T: PartialEq>(
    installed: &mut T,
    incoming: T,
    revision: impl Fn(&T) -> u64,
    family: &'static str,
) -> Result<Observation, UiError> {
    let observation = compare_revision(
        revision(installed),
        revision(&incoming),
        || incoming == *installed,
        || {
            UiError::protocol(format!(
                "inconsistent {family} snapshot observation revision"
            ))
        },
    )?;
    if observation == Observation::Installed {
        *installed = incoming;
    }
    Ok(observation)
}

/// Classify incoming revisions and lazily check equality or produce a conflict error on ties.
pub(super) fn compare_revision(
    installed: u64,
    incoming: u64,
    equal: impl FnOnce() -> bool,
    conflict: impl FnOnce() -> UiError,
) -> Result<Observation, UiError> {
    use std::cmp::Ordering;
    match incoming.cmp(&installed) {
        Ordering::Less => Ok(Observation::Stale),
        Ordering::Greater => Ok(Observation::Installed),
        Ordering::Equal if equal() => Ok(Observation::Current),
        Ordering::Equal => Err(conflict()),
    }
}

/// Order model generations while preventing stale progress from reversing terminal state.
pub(super) fn merge_model_snapshot(
    target: &mut Option<ModelUiState>,
    incoming: ModelUiState,
) -> Result<Observation, UiError> {
    let Some(installed) = target.as_mut() else {
        *target = Some(incoming);
        return Ok(Observation::Installed);
    };
    if incoming.generation < installed.generation {
        return Ok(Observation::Stale);
    }
    if incoming.generation == installed.generation {
        if *installed == incoming {
            return Ok(Observation::Current);
        }
        if !installed.active && incoming.active {
            return Ok(Observation::Stale);
        }
        if !installed.active
            || (incoming.active
                && incoming.terminal.outcome != ModelSelectionOutcome::CancellationRequested)
        {
            if installed.active
                && incoming.progress.stage == crate::generated::ModelProgressStage::Idle
                && installed.progress.stage != crate::generated::ModelProgressStage::Idle
            {
                return Ok(Observation::Stale);
            }
            return Err(UiError::protocol(
                "inconsistent Model observation generation",
            ));
        }
    }
    *installed = incoming;
    Ok(Observation::Installed)
}

/// Apply the common revision checks to presentation state.
pub(super) fn merge_presentation_snapshot(
    target: &mut Option<PresentationState>,
    incoming: PresentationState,
) -> Result<Observation, UiError> {
    merge_observation(target, incoming, |value| value.revision, "Presentation")
}

/// Advance export separately from visual state so delayed snapshots cannot undo export progress.
pub(super) fn merge_explore_snapshot(
    target: &mut Option<crate::generated::ExploreSnapshot>,
    mut incoming: crate::generated::ExploreSnapshot,
) -> Result<Observation, UiError> {
    // Export and visual state advance independently. A delayed visual snapshot
    // cannot undo newer export progress, and export does not invalidate pixels.
    let export = if let Some(installed) = target.as_ref() {
        let mut export = installed.datasetexport.clone();
        merge_record(
            &mut export,
            incoming.datasetexport,
            |value| value.revision,
            "Explore export",
        )?;
        incoming.datasetexport = installed.datasetexport.clone();
        Some(export)
    } else {
        None
    };
    if crate::integration_control::reporting_enabled()
        && let Some(installed) = target.as_ref()
        && installed.revision == incoming.revision
        && installed != &incoming
    {
        let mut fields = String::new();
        installed.visit_differing_fields(&incoming, |field| {
            if !fields.is_empty() {
                fields.push(',');
            }
            fields.push_str(field);
        });
        crate::integration_control::report_snapshot_conflict("Explore", incoming.revision, &fields);
    }
    let observation = merge_observation(target, incoming, |value| value.revision, "Explore")?;
    if let Some(export) = export {
        target
            .as_mut()
            .expect("installed Explore snapshot")
            .datasetexport = export;
    }
    Ok(observation)
}

/// Validate terminal generation and outcome ordering against the installed computation.
pub(super) fn merge_compute_state(
    target: &mut ComputeUiState,
    mut incoming: ComputeUiState,
) -> Result<Observation, UiError> {
    if incoming.terminal.generation > incoming.generationfrontier {
        return Err(UiError::protocol(
            "Compute snapshot terminal exceeds its generation frontier",
        ));
    }
    if incoming.generationfrontier < target.generationfrontier {
        return Ok(Observation::Stale);
    }
    if incoming.generationfrontier > target.generationfrontier {
        *target = incoming;
        return Ok(Observation::Installed);
    }
    if compute_outcome_is_final(target.terminal.outcome) {
        if !compute_outcome_is_final(incoming.terminal.outcome) {
            return Ok(Observation::Stale);
        }
        if incoming.terminal != target.terminal {
            return Err(UiError::protocol(
                "inconsistent final Compute snapshot for one generation",
            ));
        }
        return Ok(Observation::Current);
    }
    if incoming.progress.sequence < target.progress.sequence {
        incoming.progress = target.progress.clone();
    }
    if compute_outcome_rank(incoming.terminal.outcome)
        < compute_outcome_rank(target.terminal.outcome)
    {
        incoming.terminal = target.terminal.clone();
        incoming.active = target.active;
    }
    if incoming == *target {
        return Ok(Observation::Current);
    }
    *target = incoming;
    Ok(Observation::Installed)
}

/// Trial a computation merge on a clone and return both proposed state and disposition.
pub(super) fn stage_compute_state(
    current: &ComputeUiState,
    incoming: ComputeUiState,
) -> Result<(ComputeUiState, Observation), UiError> {
    let mut operation = current.clone();
    let observation = merge_compute_state(&mut operation, incoming)?;
    Ok((operation, observation))
}

/// Accept initial compute state or merge into the existing operation.
pub(super) fn merge_compute_snapshot(
    target: &mut Option<ComputeUiState>,
    incoming: ComputeUiState,
) -> Result<Observation, UiError> {
    match target {
        Some(target) => merge_compute_state(target, incoming),
        None => {
            *target = Some(incoming);
            Ok(Observation::Installed)
        }
    }
}

/// Compare generation, revision and terminal progression before admitting compile state.
fn compare_dataset_compile(
    installed: &crate::generated::ArtifactCompileState,
    incoming: &crate::generated::ArtifactCompileState,
) -> Result<Observation, UiError> {
    if incoming.generation < installed.generation || incoming.revision < installed.revision {
        return Ok(Observation::Stale);
    }
    if incoming.revision == installed.revision {
        return if incoming == installed {
            Ok(Observation::Current)
        } else {
            Err(UiError::protocol(
                "inconsistent Dataset compile state revision",
            ))
        };
    }
    if incoming.generation == installed.generation {
        if artifact_outcome_is_final(installed.terminal.outcome) {
            if artifact_outcome_is_final(incoming.terminal.outcome)
                && incoming.terminal != installed.terminal
            {
                return Err(UiError::protocol(
                    "inconsistent final Dataset snapshot for one generation",
                ));
            }
            return Ok(Observation::Stale);
        }
        if artifact_outcome_rank(incoming.terminal.outcome)
            < artifact_outcome_rank(installed.terminal.outcome)
        {
            return Ok(Observation::Stale);
        }
        if installed.active
            && (!incoming.active && !artifact_outcome_is_final(incoming.terminal.outcome)
                || incoming.progress.phase == crate::generated::DatasetCompilePhase::Idle
                    && installed.progress.phase != crate::generated::DatasetCompilePhase::Idle)
        {
            return Ok(Observation::Stale);
        }
    }
    Ok(Observation::Installed)
}

/// Preserve full inspection updates even when the compilation revision is unchanged.
pub(super) fn merge_dataset_state(
    target: &mut Option<crate::generated::ArtifactUiState>,
    incoming: crate::generated::ArtifactUiState,
) -> Result<Observation, UiError> {
    let Some(installed) = target.as_mut() else {
        *target = Some(incoming);
        return Ok(Observation::Installed);
    };
    let observation = compare_dataset_compile(
        &crate::generated::ArtifactCompileState::from(&*installed),
        &crate::generated::ArtifactCompileState::from(&incoming),
    )?;
    if observation != Observation::Stale {
        // Inspection belongs to full snapshots, including an unchanged compile
        // revision from a later inspection or reconnect.
        *installed = incoming;
    }
    Ok(observation)
}

/// Merge independently versioned collection data before ordering the Live snapshot.
pub(super) fn merge_live_snapshot(
    target: &mut Option<LiveSnapshot>,
    mut incoming: LiveSnapshot,
) -> Result<Observation, UiError> {
    if let Some(installed) = target.as_mut() {
        merge_record(
            &mut installed.collection,
            incoming.collection,
            |value| value.revision,
            "Live collection",
        )?;
        incoming.collection = installed.collection.clone();
    }
    merge_observation(target, incoming, |value| value.revision, "Live")
}

/// Keep admitted inference capacity stable within a generation and reject conflicting facts.
pub(super) fn merge_execution_facts(
    current: &crate::generated::ExecutionFacts,
    incoming: crate::generated::ExecutionFacts,
) -> Result<crate::generated::ExecutionFacts, UiError> {
    if incoming.operationgeneration < current.operationgeneration {
        return Ok(current.clone());
    }
    if incoming.operationgeneration == current.operationgeneration && current.admittedcapacity != 0
    {
        if incoming.admittedcapacity == 0 {
            return Ok(current.clone());
        }
        if incoming != *current {
            return Err(UiError::protocol(
                "inconsistent inference capacity for one operation",
            ));
        }
    }
    Ok(incoming)
}

/// Merge prediction progress while preserving newer execution facts and terminal outcomes.
pub(super) fn merge_predict_progress(
    target: &mut Option<PredictSnapshot>,
    mut incoming: crate::generated::PredictProgressState,
) -> Result<Observation, UiError> {
    let Some(installed) = target.as_mut() else {
        return Err(UiError::protocol(
            "Predict progress arrived before bootstrap",
        ));
    };
    let observation = compare_revision(
        installed.revision,
        incoming.revision,
        || incoming.matches_snapshot(installed),
        || UiError::protocol("inconsistent Predict progress revision"),
    )?;
    if observation != Observation::Installed {
        return Ok(observation);
    }
    let (operation, outcome) = stage_compute_state(&installed.operation, incoming.operation)?;
    if outcome == Observation::Stale {
        return Ok(Observation::Stale);
    }
    incoming.operation = operation;
    incoming.execution = merge_execution_facts(&installed.execution, incoming.execution)?;
    incoming.apply_into(installed);
    Ok(Observation::Installed)
}

/// Compare full prediction state against its baseline independently of later scalar progress.
pub(super) fn merge_predict_snapshot(
    target: &mut Option<PredictSnapshot>,
    full_progress: &mut Option<crate::generated::PredictProgressState>,
    mut incoming: PredictSnapshot,
) -> Result<Observation, UiError> {
    use crate::generated::PredictProgressState;
    let full = PredictProgressState::from(&incoming);
    let Some(installed) = target.as_mut() else {
        *full_progress = Some(full);
        *target = Some(incoming);
        return Ok(Observation::Installed);
    };
    let previous_full = full_progress
        .as_ref()
        .expect("installed Predict full observation");
    if incoming.revision < previous_full.revision {
        return Ok(Observation::Stale);
    }
    let latest = PredictProgressState::from(&*installed);
    if incoming.revision == previous_full.revision {
        if full != *previous_full {
            return Err(UiError::protocol("inconsistent Predict snapshot revision"));
        }
        // Compare the full image without copying retained labels or mistaking
        // newer scalar observations for a conflicting full snapshot.
        latest.apply_to(&mut incoming);
        return if incoming == *installed {
            Ok(Observation::Current)
        } else {
            Err(UiError::protocol("inconsistent Predict snapshot revision"))
        };
    }
    let (operation, outcome) = stage_compute_state(&installed.operation, incoming.operation)?;
    if outcome == Observation::Stale {
        return Ok(Observation::Stale);
    }
    incoming.operation = operation;
    if incoming.revision < latest.revision {
        latest.apply_to(&mut incoming);
    } else if incoming.revision == latest.revision && full != latest {
        return Err(UiError::protocol("inconsistent Predict progress revision"));
    }
    incoming.execution = merge_execution_facts(&installed.execution, incoming.execution)?;
    *full_progress = Some(full);
    *installed = incoming;
    Ok(Observation::Installed)
}

/// Identify outcomes that end computation after success, failure, refusal or cancellation.
const fn compute_outcome_is_final(outcome: ComputeOperationOutcome) -> bool {
    compute_outcome_rank(outcome) == compute_outcome_rank(ComputeOperationOutcome::Succeeded)
}

/// Order computation states from idle through running and cancellation to final outcomes.
const fn compute_outcome_rank(outcome: ComputeOperationOutcome) -> u8 {
    match outcome {
        ComputeOperationOutcome::Idle => 0,
        ComputeOperationOutcome::Running => 1,
        ComputeOperationOutcome::CancellationRequested => 2,
        ComputeOperationOutcome::Succeeded
        | ComputeOperationOutcome::Failed
        | ComputeOperationOutcome::Cancelled
        | ComputeOperationOutcome::Refused => 3,
    }
}

/// Recognize artifact outcomes after which cancellation is no longer pending.
const fn artifact_outcome_is_final(outcome: crate::generated::ArtifactTerminalOutcome) -> bool {
    artifact_outcome_rank(outcome)
        == artifact_outcome_rank(crate::generated::ArtifactTerminalOutcome::Succeeded)
}

/// Rank idle, cancellation requested and final artifact outcomes for merge checks.
const fn artifact_outcome_rank(outcome: crate::generated::ArtifactTerminalOutcome) -> u8 {
    match outcome {
        crate::generated::ArtifactTerminalOutcome::Idle => 0,
        crate::generated::ArtifactTerminalOutcome::CancellationRequested => 1,
        crate::generated::ArtifactTerminalOutcome::Succeeded
        | crate::generated::ArtifactTerminalOutcome::Failed
        | crate::generated::ArtifactTerminalOutcome::Cancelled
        | crate::generated::ArtifactTerminalOutcome::Refused => 2,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;

    #[test]
    fn application_model_retains_authoritative_component_snapshots() {
        let model = bootstrapped();
        assert!(model.settings_snapshot.is_some());
        assert!(model.explore.snapshot.is_some());
        assert!(model.annotation.snapshot.is_some());
    }

    #[test]
    fn bootstrap_is_atomic_and_fingerprint_checked() {
        let snapshots = crate::generated::application_snapshot_defaults().unwrap();
        let complete: Vec<_> = snapshots.iter().map(|fact| fact.value.clone()).collect();
        let mut model = ApplicationModel::default();
        assert!(model.install_bootstrap([0, 0], complete.clone()).is_err());
        let mut missing = complete.clone();
        missing.pop();
        assert!(
            model
                .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, missing)
                .is_err()
        );
        let mut duplicate = complete.clone();
        duplicate[0] = duplicate[1].clone();
        assert!(
            model
                .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, duplicate)
                .is_err()
        );
        assert_eq!(model.connection, ConnectionState::Connecting);
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, complete)
            .unwrap();
        assert_eq!(model.connection, ConnectionState::Connected);
    }

    #[test]
    fn training_progress_compares_only_shared_fields_and_retires_conflicting_replies() {
        use crate::generated::{
            TrainingApplicationEvent, TrainingApplicationProjection, TrainingProgress,
        };
        let mut model = bootstrapped();
        let original = model.workflow.training.as_ref().unwrap().clone();
        let mut progress = TrainingProgress::from(&original);
        assert_eq!(
            model.install_training_progress(progress.clone()),
            Ok(Observation::Current)
        );
        progress.local.progress.status = "worker changed".into();
        assert!(
            model
                .project_training_event(TrainingApplicationEvent::TrainingProgress(
                    progress.clone()
                ))
                .is_err()
        );
        assert!(model.notices.is_empty());
        assert_eq!(model.workflow.training.as_ref(), Some(&original));
        progress.revision += 1;
        assert_eq!(
            model.install_training_progress(progress.clone()),
            Ok(Observation::Installed)
        );
        let installed = model.workflow.training.as_ref().unwrap();
        assert!(progress.matches_snapshot(installed));
        assert_eq!(installed.offers, original.offers);
        assert_eq!(installed.remote, original.remote);
        assert_eq!(installed.inspection, original.inspection);
        let mut conflict = installed.clone();
        conflict.local.progress.status.clear();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::TrainingStop)
            .unwrap();
        model.reduce_reply(correlation, Ok(ApplicationReply::TrainingStop(conflict)));
        assert_eq!(model.pending_count(), 0);
        assert_eq!(model.notices.len(), 1);
        assert_eq!(
            model.notices.latest().unwrap().origin,
            notices::Origin::Protocol
        );
        assert!(progress.matches_snapshot(model.workflow.training.as_ref().unwrap()));
        assert_eq!(
            model.install_training_progress(TrainingProgress::from(&original)),
            Ok(Observation::Stale)
        );
    }

    #[test]
    fn compute_merge_ignores_stale_activity_after_terminal() {
        let crate::generated::ApplicationSnapshot::Validation(installed) =
            crate::generated::application_snapshot_defaults()
                .unwrap()
                .into_iter()
                .find_map(|fact| match fact.value {
                    crate::generated::ApplicationSnapshot::Validation(value) => {
                        Some(crate::generated::ApplicationSnapshot::Validation(value))
                    }
                    _ => None,
                })
                .unwrap()
        else {
            unreachable!()
        };
        let mut installed = installed.operation;
        installed.generationfrontier = 4;
        installed.active = true;
        installed.terminal.generation = 4;
        installed.terminal.outcome = ComputeOperationOutcome::Running;
        let stale = installed.clone();
        let mut terminal = installed.clone();
        terminal.active = false;
        terminal.terminal.outcome = ComputeOperationOutcome::Succeeded;
        assert_eq!(
            merge_compute_state(&mut installed, terminal.clone()).unwrap(),
            Observation::Installed
        );
        assert_eq!(
            merge_compute_state(&mut installed, stale).unwrap(),
            Observation::Stale
        );
        assert_eq!(installed, terminal);
    }

    #[test]
    fn reconnect_restores_the_native_dialog_and_rejects_older_page_and_duplicate_terminal_observations()
     {
        let fact = &crate::generated::FILE_DIALOGS[0];
        let admission = settings_dialog_admission(fact, 4, 5);
        let artifact = &crate::generated::MODEL_ARTIFACT_DIALOGS[0];
        let settings = bootstrapped().settings_snapshot.unwrap();
        let bootstrap = |dialog: &FileDialogSnapshot| {
            let mut model = ApplicationModel::default();
            model
                .install_bootstrap(
                    crate::generated::SCHEMA_FINGERPRINT,
                    dialog_bootstrap(dialog, &settings, false),
                )
                .unwrap();
            model
        };
        for (target, title, filter) in [
            (admission.target.clone(), fact.title, fact.filter),
            (
                FileDialogTarget::ModelArtifactTarget(artifact.target.clone()),
                artifact.dialog.title.as_ref(),
                artifact.dialog.filter.as_ref(),
            ),
        ] {
            let mut active = admission.clone();
            active.target = target.clone();
            active.revision += 1;
            let page = active.page.as_mut().unwrap();
            page.loading = false;
            page.root = "/fixture".into();
            page.location = "/fixture/folder".into();
            page.title = title.into();
            page.filter = filter.into();
            let mut model = bootstrap(&active);
            let recovered = model.dialog_context().unwrap();
            assert_eq!(recovered.target, target);
            assert_eq!(recovered.title, title);
            assert!(model.dialog_stop_available());
            let mut older = active.clone();
            older.revision -= 1;
            older.page.as_mut().unwrap().loading = true;
            let changed = |snapshot| {
                ApplicationEvent::FileDialogFileDialogChanged(crate::generated::FileDialogChanged {
                    snapshot,
                })
            };
            model.reduce_event(changed(older));
            model.reduce_event(changed(active.clone()));
            assert_eq!(model.file_dialog, Some(active.clone()));
            assert!(model.notices.is_empty());

            let terminal = FileDialogSnapshot {
                revision: active.revision + 1,
                active: false,
                page: None,
                ..active.clone()
            };
            let detail = "Cannot open the launch directory";
            let failed =
                ApplicationEvent::FileDialogFileDialogFailed(crate::generated::FileDialogFailed {
                    snapshot: terminal.clone(),
                    detail: detail.into(),
                });
            model.reduce_event(failed.clone());
            let notice = model.notices.latest().unwrap().clone();
            assert_eq!(notice.origin, notices::Origin::Dialog);
            assert_eq!(notice.detail, detail);
            model.reduce_event(failed.clone());
            model.reduce_event(changed(active));
            assert_eq!(model.notices.len(), 1);
            assert_eq!(model.notices.latest(), Some(&notice));
            assert_eq!(model.file_dialog, Some(terminal.clone()));
            assert!(model.dialog_context().is_none());
            model.notices.dismiss(notice.id);
            model.reduce_event(failed.clone());
            assert!(model.notices.is_empty());
            let mut historical = bootstrap(&terminal);
            historical.reduce_event(failed);
            assert!(historical.notices.is_empty());
            assert!(historical.dialog_context().is_none());
        }
    }

    #[test]
    fn live_picker_validates_the_opening_target_and_retains_cancellation_after_replacement() {
        use crate::application_codec::{FromApplicationValue, IntoApplicationValue};
        use crate::generated::{
            FileDialogChanged, FileDialogCompleted, LiveSlotTarget, SCHEMA_FINGERPRINT,
        };
        let mut settings = bootstrapped().settings_snapshot.unwrap();
        let active = live_model_picker(&settings);
        let opening = settings.live_slot_target();
        settings.livemembershipversion += 1;
        let replacement = settings.live_slot_target();
        let completed = |snapshot| {
            ApplicationEvent::FileDialogFileDialogCompleted(FileDialogCompleted { snapshot })
        };
        let mut cancelled = dialog_completion(
            active.target.clone(),
            active.generation,
            active.revision + 2,
            None,
        );
        cancelled.livetarget = active.livetarget.clone();

        let mut missing = active.clone();
        missing.livetarget = None;
        let mut out_of_range = active.clone();
        out_of_range.livetarget.as_mut().unwrap().slot = settings.livemodelcapacity;
        assert!(
            FileDialogSnapshot::from_application_transport_value(
                out_of_range.into_application_transport_value()
            )
            .is_err()
        );
        let mut unexpected = settings_dialog_admission(&crate::generated::FILE_DIALOGS[0], 5, 3);
        unexpected.livetarget = Some(opening.clone());
        for malformed in [missing, unexpected] {
            let mut model = ApplicationModel::default();
            assert!(
                model
                    .install_bootstrap(
                        SCHEMA_FINGERPRINT,
                        dialog_bootstrap(&malformed, &settings, false),
                    )
                    .is_err()
            );
            assert!(model.dialog_context().is_none());
        }

        let mut recovered = ApplicationModel::default();
        recovered
            .install_bootstrap(
                SCHEMA_FINGERPRINT,
                dialog_bootstrap(&active, &settings, true),
            )
            .unwrap();
        for invalid in [
            None,
            Some(replacement),
            Some(LiveSlotTarget { slot: 1, ..opening }),
        ] {
            let mut terminal = cancelled.clone();
            terminal.livetarget = invalid.clone();
            let mut local = bootstrapped();
            local.register_model_dialog(&active.target).unwrap();
            local.reduce_event(completed(terminal.clone()));
            assert_eq!(local.notices.latest().unwrap().kind, UiErrorKind::Protocol);
            assert!(local.dialog_context().is_none());
            let mut changed = active.clone();
            changed.livetarget = invalid;
            changed.revision += 1;
            let page = ApplicationEvent::FileDialogFileDialogChanged(FileDialogChanged {
                snapshot: changed,
            });
            for event in [page, completed(terminal)] {
                let mut model = recovered.clone();
                model.reduce_event(event);
                assert_eq!(model.notices.latest().unwrap().kind, UiErrorKind::Protocol);
                assert_eq!(model.file_dialog.as_ref(), Some(&active));
                assert!(model.dialog_stop_available());
            }
        }
        let stop = recovered
            .begin_intent(ApplicationIntentEndpoint::FileDialogStop)
            .unwrap();
        recovered.reduce_event(completed(cancelled.clone()));
        recovered.reduce_reply(
            stop,
            Ok(ApplicationReply::FileDialogStop(cancelled.clone())),
        );
        assert_eq!(recovered.file_dialog, Some(cancelled));
        assert!(recovered.dialog_context().is_none());
        assert!(recovered.notices.is_empty());
    }

    #[test]
    fn dialog_terminal_wins_over_late_active_observation() {
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        let mut model = bootstrapped();
        model.register_dialog(fact, FeatureId::Train).unwrap();
        let open = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        let loading = settings_dialog_admission(fact, 7, 21);
        let mut active = loading.clone();
        active.revision += 1;
        let page = active.page.as_mut().unwrap();
        page.loading = false;
        page.root = "/fixture".into();
        page.location = "/fixture".into();
        let changed = |snapshot| {
            ApplicationEvent::FileDialogFileDialogChanged(crate::generated::FileDialogChanged {
                snapshot,
            })
        };
        model.reduce_event(changed(active.clone()));
        model.reduce_reply(open, Ok(ApplicationReply::FileDialogOpen(loading)));
        assert_eq!(model.pending_count(), 0);
        assert_eq!(model.file_dialog, Some(active.clone()));
        assert!(model.notices.is_empty());

        let completed = |snapshot| {
            ApplicationEvent::FileDialogFileDialogCompleted(crate::generated::FileDialogCompleted {
                snapshot,
            })
        };
        let terminal = dialog_completion(
            active.target.clone(),
            active.generation,
            active.revision + 2,
            None,
        );
        let mut page_conflict = active.clone();
        page_conflict.page.as_mut().unwrap().showhidden = true;
        let terminal_conflict = FileDialogSnapshot {
            revision: active.revision,
            ..terminal.clone()
        };
        // Independent histories ensure that every rejected delivery reports its own conflict.
        let mut changed_page = model.clone();
        changed_page.reduce_event(changed(page_conflict));
        let mut terminal_event = model.clone();
        terminal_event.reduce_event(completed(terminal_conflict.clone()));
        let mut terminal_reply = model.clone();
        let browse = terminal_reply
            .begin_intent(ApplicationIntentEndpoint::FileDialogBrowse)
            .unwrap();
        terminal_reply.reduce_reply(
            browse,
            Ok(ApplicationReply::FileDialogBrowse(terminal_conflict)),
        );
        for ready in [&changed_page, &terminal_event, &terminal_reply] {
            assert_eq!(ready.notices.len(), 1);
            assert_eq!(ready.notices.latest().unwrap().kind, UiErrorKind::Protocol);
            assert_eq!(ready.file_dialog, Some(active.clone()));
            assert_eq!(ready.dialog_context().unwrap().target, active.target);
            assert_eq!(ready.pending_count(), 0);
            assert!(ready.dialog_browse_available());
            assert!(ready.dialog_stop_available());
        }

        let browse = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogBrowse)
            .unwrap();
        model.reduce_event(completed(terminal.clone()));
        model.reduce_event(changed(active.clone()));
        assert!(model.has_pending(ApplicationIntentEndpoint::FileDialogBrowse));
        assert!(model.notices.is_empty());
        let mut reply_conflict = model.clone();
        let mut late = active.clone();
        late.revision += 1;
        late.page.as_mut().unwrap().loading = true;
        model.reduce_reply(browse, Ok(ApplicationReply::FileDialogBrowse(late)));
        assert_eq!(model.pending_count(), 0);
        assert_eq!(model.file_dialog, Some(terminal.clone()));
        assert!(model.dialog_context().is_none());
        assert!(model.notices.is_empty());

        active.revision = terminal.revision;
        model.reduce_event(changed(active.clone()));
        reply_conflict.reduce_reply(browse, Ok(ApplicationReply::FileDialogBrowse(active)));
        for closed in [&model, &reply_conflict] {
            assert_eq!(closed.notices.latest().unwrap().kind, UiErrorKind::Protocol);
            assert_eq!(closed.file_dialog.as_ref(), Some(&terminal));
            assert!(closed.dialog_context().is_none());
            assert_eq!(closed.pending_count(), 0);
            assert!(!closed.dialog_browse_available());
            assert!(!closed.dialog_stop_available());
        }
    }

    #[test]
    fn dialog_reply_kind_identity_and_current_terminal_share_one_installation_path() {
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        let snapshot = settings_dialog_admission(fact, 11, 31);
        let unrelated_target =
            FileDialogTarget::SettingsFieldTarget(crate::generated::SettingsFieldTarget {
                stableid: fact.stable_field_id + 1,
            });
        let mut malformed = dialog_completion(
            snapshot.target.clone(),
            snapshot.generation,
            snapshot.revision + 1,
            None,
        );
        malformed.selection.as_mut().unwrap().target = unrelated_target.clone();
        for (context, reply) in [
            (
                ApplicationIntentEndpoint::FileDialogOpen,
                ApplicationReply::FileDialogStop(snapshot.clone()),
            ),
            (
                ApplicationIntentEndpoint::FileDialogStop,
                ApplicationReply::FileDialogOpen(snapshot.clone()),
            ),
            (
                ApplicationIntentEndpoint::FileDialogOpen,
                ApplicationReply::FileDialogOpen(FileDialogSnapshot {
                    target: unrelated_target,
                    ..snapshot.clone()
                }),
            ),
            (
                ApplicationIntentEndpoint::FileDialogOpen,
                ApplicationReply::FileDialogOpen(malformed.clone()),
            ),
        ] {
            let mut model = bootstrapped();
            model.register_dialog(fact, FeatureId::Train).unwrap();
            let correlation = model.begin_intent(context).unwrap();
            let installed = model.file_dialog.clone();
            model.reduce_reply(correlation, Ok(reply));
            assert_eq!(model.file_dialog, installed);
            assert!(model.dialog_context().is_none());
            assert_eq!(model.notices.latest().unwrap().kind, UiErrorKind::Protocol);
        }

        let mut initial = bootstrapped();
        initial.register_dialog(fact, FeatureId::Train).unwrap();
        let installed = initial.file_dialog.clone();
        initial.reduce_event(ApplicationEvent::FileDialogFileDialogCompleted(
            crate::generated::FileDialogCompleted {
                snapshot: malformed,
            },
        ));
        assert_eq!(initial.file_dialog, installed);
        assert!(initial.dialog_context().is_none());
        assert_eq!(
            initial.notices.latest().unwrap().kind,
            UiErrorKind::Protocol
        );

        let mut model = bootstrapped();
        model.register_dialog(fact, FeatureId::Train).unwrap();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        let terminal = dialog_completion(
            snapshot.target.clone(),
            snapshot.generation,
            snapshot.revision + 2,
            None,
        );
        model.file_dialog = Some(terminal.clone());
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::FileDialogOpen(terminal.clone())),
        );
        assert_eq!(model.file_dialog, Some(terminal));
        assert!(model.dialog_context().is_none());
        assert!(model.notices.is_empty());
    }

    #[test]
    fn model_dialog_terminals_correlate_the_complete_registered_target() {
        use crate::generated::ModelArtifactTarget;
        let fact = crate::generated::MODEL_ARTIFACT_DIALOGS.first().unwrap();
        let terminal = |generation, target: ModelArtifactTarget, selected: bool| {
            dialog_completion(
                FileDialogTarget::ModelArtifactTarget(target),
                generation,
                9,
                selected.then_some("/tmp/model.pth"),
            )
        };
        let complete = |snapshot| {
            ApplicationEvent::FileDialogFileDialogCompleted(crate::generated::FileDialogCompleted {
                snapshot,
            })
        };
        for selected in [true, false] {
            let mut model = bootstrapped();
            model
                .register_model_dialog(&FileDialogTarget::ModelArtifactTarget(fact.target.clone()))
                .unwrap();
            let settled = terminal(7, fact.target.clone(), selected);
            model.reduce_event(complete(settled.clone()));
            assert_eq!(model.file_dialog, Some(settled));
            assert!(model.notices.is_empty());
            assert!(model.dialog_context().is_none());
        }

        let mut failed = bootstrapped();
        failed
            .register_model_dialog(&FileDialogTarget::ModelArtifactTarget(fact.target.clone()))
            .unwrap();
        let failure = FileDialogSnapshot {
            page: None,
            revision: 9,
            generation: 8,
            active: false,
            cancellationrequested: false,
            target: FileDialogTarget::ModelArtifactTarget(fact.target.clone()),
            livetarget: None,
            selection: None,
        };
        failed.reduce_event(ApplicationEvent::FileDialogFileDialogFailed(
            crate::generated::FileDialogFailed {
                snapshot: failure.clone(),
                detail: "Listing unavailable".into(),
            },
        ));
        assert_eq!(failed.file_dialog, Some(failure));
        assert_eq!(
            failed.notices.latest().unwrap().detail,
            "Listing unavailable"
        );

        for wrong_target in [
            ModelArtifactTarget {
                stableid: fact.stable_field_id.wrapping_add(1),
                ..fact.target.clone()
            },
            ModelArtifactTarget {
                workflow: FeatureId::Validate,
                ..fact.target.clone()
            },
            ModelArtifactTarget {
                input: crate::generated::ModelArtifactInputKind::Onnx,
                ..fact.target.clone()
            },
        ] {
            let mut mismatched = bootstrapped();
            mismatched
                .register_model_dialog(&FileDialogTarget::ModelArtifactTarget(fact.target.clone()))
                .unwrap();
            let previous = mismatched.file_dialog.clone();
            mismatched.reduce_event(complete(terminal(9, wrong_target, true)));
            assert_eq!(mismatched.file_dialog, previous);
            assert_eq!(
                mismatched.notices.latest().unwrap().kind,
                UiErrorKind::Protocol
            );
        }

        let mut stale = bootstrapped();
        stale.file_dialog = Some(terminal(11, fact.target.clone(), true));
        stale
            .register_model_dialog(&FileDialogTarget::ModelArtifactTarget(fact.target.clone()))
            .unwrap();
        stale.reduce_event(complete(terminal(10, fact.target.clone(), true)));
        assert_eq!(stale.file_dialog.as_ref().unwrap().generation, 11);
        assert!(stale.notices.is_empty());
        assert!(stale.dialog_context().is_some());
    }

    #[test]
    fn native_training_failure_wins_over_late_admission_reply() {
        let mut model = bootstrapped();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::TrainingQuery)
            .unwrap();
        let mut admitted = model.workflow.training.clone().unwrap();
        admitted.revision += 1;
        admitted.activity = crate::generated::TrainingActivity::ProviderQuery;
        admitted.offers.revision += 1;
        let mut failed = admitted.clone();
        failed.revision += 1;
        failed.activity = crate::generated::TrainingActivity::Idle;
        failed.offers.revision += 1;
        failed.offers.outcome = crate::generated::ProviderQueryOutcome::Failed;
        failed.offers.detail = "provider unavailable".into();
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(
            crate::generated::TrainingChanged {
                snapshot: failed.clone(),
            },
        ));
        assert_eq!(
            model.notices.latest().unwrap().detail,
            "provider unavailable"
        );
        model.notices.dismiss_all();
        model.reduce_reply(correlation, Ok(ApplicationReply::TrainingQuery(admitted)));
        assert_eq!(model.workflow.training, Some(failed));
        assert!(model.notices.is_empty());
    }

    #[test]
    fn dataset_terminal_and_progress_ordering_preserve_native_truth() {
        let mut model = bootstrapped();
        let compile = model
            .begin_intent(ApplicationIntentEndpoint::DatasetCompile)
            .unwrap();
        let mut active = model.workflow.dataset.clone().unwrap();
        active.generation += 1;
        active.revision += 1;
        active.active = true;
        active.progress.phase = crate::generated::DatasetCompilePhase::Pixels;
        active.progress.activity = "Encoding images".into();
        active.progress.completed = 12;
        active.progress.total = 40;
        model.reduce_event(ApplicationEvent::DatasetDatasetChanged(
            crate::generated::DatasetChanged {
                snapshot: active.clone(),
            },
        ));
        assert_eq!(
            model.workflow.dataset.as_ref().unwrap().progress.completed,
            12
        );
        let mut settled = active.clone();
        settled.revision += 1;
        settled.active = false;
        settled.terminal.outcome = crate::generated::ArtifactTerminalOutcome::Cancelled;
        model.reduce_event(ApplicationEvent::DatasetDatasetChanged(
            crate::generated::DatasetChanged {
                snapshot: settled.clone(),
            },
        ));
        model.reduce_reply(compile, Ok(ApplicationReply::DatasetCompile(active)));
        assert_eq!(model.workflow.dataset, Some(settled));
    }

    #[test]
    fn dataset_revisions_preserve_repairs_stop_settlement_and_reconnect() {
        let mut model = bootstrapped();
        let mut state = model.workflow.dataset.clone().unwrap();
        state.generation = 1;
        state.revision = 1;
        state.active = true;
        state.progress.phase = crate::generated::DatasetCompilePhase::Pixels;
        state.progress.total = 100;
        state.progress.completed = 70;
        model.install_dataset_snapshot(state.clone()).unwrap();
        let original = state.clone();
        state.revision += 1;
        state.progress.completed = 40;
        state.progress.tracks.pixels.invalidated = 30;
        model.install_dataset_progress((&state).into()).unwrap();
        assert_eq!(
            model.workflow.dataset.as_ref().unwrap().progress.completed,
            40
        );
        assert_eq!(
            model.install_dataset_snapshot(original.clone()).unwrap(),
            Observation::Stale
        );
        state.revision += 1;
        state.terminal.outcome = crate::generated::ArtifactTerminalOutcome::CancellationRequested;
        model.install_dataset_snapshot(state.clone()).unwrap();
        let stopping = state.clone();
        state.revision += 1;
        state.active = false;
        state.terminal.outcome = crate::generated::ArtifactTerminalOutcome::Cancelled;
        model.install_dataset_snapshot(state.clone()).unwrap();
        assert_eq!(
            model.install_dataset_snapshot(stopping).unwrap(),
            Observation::Stale
        );
        assert_eq!(
            model.install_dataset_progress((&original).into()).unwrap(),
            Observation::Stale
        );
        let settled = state.clone();
        let mut conflicting = state.clone();
        conflicting.revision += 1;
        conflicting.terminal.outcome = crate::generated::ArtifactTerminalOutcome::Failed;
        assert!(model.install_dataset_snapshot(conflicting).is_err());
        state.revision += 1;
        state.generation += 1;
        state.active = true;
        state.terminal.outcome = crate::generated::ArtifactTerminalOutcome::Idle;
        state.progress.completed = 0;
        model.install_dataset_progress((&state).into()).unwrap();
        assert_eq!(
            model.install_dataset_snapshot(settled).unwrap(),
            Observation::Stale
        );
        let mut bootstrap = state.clone();
        bootstrap.inspection.detail = "retained inspection".into();
        model.install_dataset_snapshot(bootstrap.clone()).unwrap();
        assert_eq!(model.workflow.dataset, Some(bootstrap));
        let mut conflict: crate::generated::ArtifactCompileState = (&state).into();
        conflict.progress.completed = 1;
        assert!(model.install_dataset_progress(conflict).is_err());
    }

    #[test]
    fn visual_reducers_ignore_late_admission_and_equal_conflicts() {
        let mut model = bootstrapped();
        let mut admitted = model.explore.snapshot.clone().unwrap();
        admitted.revision += 1;
        admitted.busy = true;
        let mut settled = admitted.clone();
        settled.revision += 1;
        settled.busy = false;
        assert_eq!(
            merge_explore_snapshot(&mut model.explore.snapshot, settled.clone()).unwrap(),
            Observation::Installed
        );
        assert_eq!(
            merge_explore_snapshot(&mut model.explore.snapshot, admitted).unwrap(),
            Observation::Stale
        );
        let mut conflicting = settled;
        conflicting.ready = !conflicting.ready;
        assert!(merge_explore_snapshot(&mut model.explore.snapshot, conflicting).is_err());
    }

    #[test]
    fn snapshot_field_comparison_preserves_root_fields_and_declaration_order() {
        let installed = explore_snapshot();
        let mut incoming = installed.clone();
        let mut fields = Vec::new();
        installed.visit_differing_fields(&incoming, |field| fields.push(field));
        assert!(fields.is_empty());
        let mut target = Some(installed.clone());
        assert_eq!(
            merge_explore_snapshot(&mut target, incoming.clone()).unwrap(),
            Observation::Current
        );

        incoming.renderpending = !incoming.renderpending;
        installed.visit_differing_fields(&incoming, |field| fields.push(field));
        assert_eq!(fields, ["renderpending"]);
        assert!(merge_explore_snapshot(&mut target, incoming.clone()).is_err());
        assert_eq!(target.as_ref(), Some(&installed));

        incoming.busy = !incoming.busy;
        incoming.selectedimage = Some(7);
        incoming.order.visibleindices.push(7);
        incoming.gallery.slots.push(true);
        fields.clear();
        installed.visit_differing_fields(&incoming, |field| fields.push(field));
        assert_eq!(
            fields,
            ["busy", "renderpending", "order", "gallery", "selectedimage"]
        );
        assert!(merge_explore_snapshot(&mut target, incoming).is_err());
        assert_eq!(target.as_ref(), Some(&installed));
    }

    #[test]
    fn live_failure_wins_over_late_admission_and_stale_failure_is_quiet() {
        let mut model = bootstrapped();
        let start = model
            .begin_intent(ApplicationIntentEndpoint::LiveStart)
            .unwrap();
        let mut admitted = model.live_snapshot.clone().unwrap();
        admitted.revision += 1;
        admitted.running = true;
        model.reduce_reply(start, Ok(ApplicationReply::LiveStart(admitted.clone())));
        let mut failed = admitted.clone();
        failed.revision += 1;
        failed.running = false;
        model.reduce_event(ApplicationEvent::LiveLiveFailed(
            crate::generated::LiveFailed {
                snapshot: failed.clone(),
                detail: "capture failed".into(),
            },
        ));
        assert_eq!(model.live_snapshot, Some(failed.clone()));
        model.notices.dismiss_all();
        model.reduce_event(ApplicationEvent::LiveLiveFailed(
            crate::generated::LiveFailed {
                snapshot: admitted,
                detail: "stale failure".into(),
            },
        ));
        assert_eq!(model.live_snapshot, Some(failed));
        assert!(model.notices.is_empty());
    }

    #[test]
    fn generated_settings_constraints_and_typography_remain_authoritative() {
        let model = bootstrapped();
        assert_eq!(
            model.typography().primary,
            model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .ui
                .fontsize
        );
        let items = crate::generated::constraint_workflowstrainrequestdeviceids();
        let leaf = crate::generated::SETTINGS_LEAVES
            .iter()
            .find(|leaf| leaf.stable_field_id == items.stable_field_id)
            .unwrap();
        assert_eq!(items.maximum_items, leaf.maximum_items);
        assert_ne!(items.maximum_items, 0);
    }

    #[test]
    fn generated_annotation_inventories_are_directly_usable() {
        assert!(
            crate::generated::ANNOTATION_TOOL_VALUES
                .contains(&crate::generated::AnnotationTool::Box)
        );
        assert!(
            crate::generated::ANNOTATION_MASK_CLEANUP_VALUES
                .contains(&crate::generated::AnnotationMaskCleanup::LargestComponent)
        );
        let request = crate::generated::AnnotationEditRequest {
            edit: crate::generated::AnnotationEdit::AnnotationUndoEdit(
                crate::generated::AnnotationUndoEdit {},
            ),
        };
        assert!(matches!(
            request.edit,
            crate::generated::AnnotationEdit::AnnotationUndoEdit(_)
        ));
    }

    #[test]
    fn local_provider_and_remote_failures_follow_their_admissions() {
        let mut local = bootstrapped();
        let start = local
            .begin_intent(ApplicationIntentEndpoint::TrainingStart)
            .unwrap();
        let mut training = local.workflow.training.clone().unwrap();
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::Local;
        training.local.generationfrontier += 1;
        training.local.active = true;
        training.local.terminal.generation = training.local.generationfrontier;
        training.local.terminal.outcome = ComputeOperationOutcome::Running;
        local.reduce_reply(start, Ok(ApplicationReply::TrainingStart(training.clone())));
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::Idle;
        training.local.active = false;
        training.local.terminal.outcome = ComputeOperationOutcome::Failed;
        let failure = "CUDA out of memory. Tried to allocate 24 MiB; 42 MiB free of 11.62 GiB. Reduce batch size or training lanes.";
        training.local.terminal.detail = failure.into();
        local.reduce_event(ApplicationEvent::TrainingTrainingChanged(
            crate::generated::TrainingChanged { snapshot: training },
        ));
        assert_eq!(local.notices.latest().unwrap().title, "Operation failed");
        assert_eq!(local.notices.latest().unwrap().detail, failure);
        let retained = &local.workflow.training.as_ref().unwrap().local;
        assert_eq!(retained.terminal.detail, failure);
        assert_eq!(local.notices.latest().unwrap().detail, failure);
        assert!(matches!(
            crate::view::workflow::progress::compute_presentation(Some(retained)),
            crate::view::workflow::progress::Presentation::Hidden
        ));

        let mut provider = bootstrapped();
        let query = provider
            .begin_intent(ApplicationIntentEndpoint::TrainingQuery)
            .unwrap();
        let mut training = provider.workflow.training.clone().unwrap();
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::ProviderQuery;
        training.offers.revision += 1;
        provider.reduce_reply(query, Ok(ApplicationReply::TrainingQuery(training.clone())));
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::Idle;
        training.offers.revision += 1;
        training.offers.outcome = crate::generated::ProviderQueryOutcome::Failed;
        training.offers.detail = "provider failed".into();
        provider.reduce_event(ApplicationEvent::TrainingTrainingChanged(
            crate::generated::TrainingChanged { snapshot: training },
        ));
        assert_eq!(provider.notices.latest().unwrap().detail, "provider failed");

        let mut remote = bootstrapped();
        let mut training = remote.workflow.training.clone().unwrap();
        training.activity = crate::generated::TrainingActivity::Idle;
        training.offers.selected = Some(crate::generated::ProviderOfferIdentity { offerid: 17 });
        let start = remote
            .begin_intent(ApplicationIntentEndpoint::TrainingStartRemote)
            .unwrap();
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::Remote;
        training.remote.revision += 1;
        training.remote.outcome = crate::generated::RemoteOperationOutcome::Idle;
        remote.reduce_reply(
            start,
            Ok(ApplicationReply::TrainingStartRemote(training.clone())),
        );
        training.revision += 1;
        training.activity = crate::generated::TrainingActivity::Idle;
        training.remote.revision += 1;
        training.remote.outcome = crate::generated::RemoteOperationOutcome::Inconclusive;
        training.remote.detail = "remote failed".into();
        remote.reduce_event(ApplicationEvent::TrainingTrainingChanged(
            crate::generated::TrainingChanged { snapshot: training },
        ));
        assert_eq!(remote.notices.latest().unwrap().detail, "remote failed");
    }
}
