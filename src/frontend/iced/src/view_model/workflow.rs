use super::notices::{Origin, failure, warning};
use crate::generated::{
    ArtifactUiState, ComputeUiState, FeatureId, FileDialogFact, TrainingSnapshot,
};
use crate::generated::{
    DatasetApplicationEvent, DatasetApplicationReply, ExportSystemApplicationEvent,
    ExportSystemApplicationReply, LiveApplicationEvent, LiveApplicationReply,
    PredictApplicationEvent, PredictApplicationReply, TrainingApplicationEvent,
    TrainingApplicationReply, ValidationApplicationEvent, ValidationApplicationReply,
};

impl crate::generated::LiveCaptureFacts {
    /// Describe recognized desktop transport and storage combinations, omitting unknown pairings.
    pub(crate) fn desktop_transfer_label(&self) -> Option<&'static str> {
        use crate::generated::{DesktopTransport, ScreenStorage};
        match (self.desktoptransport?, self.desktopstorage?) {
            (DesktopTransport::DesktopVramDma, ScreenStorage::DmaBuf) => {
                Some("DMA-BUF · direct GPU write")
            }
            (DesktopTransport::PipeWire, ScreenStorage::DmaBuf) => {
                Some("PipeWire DMA-BUF · GPU copy")
            }
            (DesktopTransport::PipeWire, ScreenStorage::SharedMemory) => {
                Some("PipeWire shared memory · CPU upload")
            }
            _ => None,
        }
    }
}

/// Combines installed workflow projections with local training and launch coordination.
#[derive(Debug, Clone)]
pub struct WorkflowModel {
    /// Tracks dataset compilation progress and inspection results.
    pub dataset: Option<ArtifactUiState>,
    /// Retains native local and remote training activity.
    pub training: Option<TrainingSnapshot>,
    /// Resolves the selected checkpoint's training capabilities.
    pub train_continuation: Continuation,
    /// Coordinates saved history with the currently admitted training run.
    pub output: TrainingOutput,
    /// Stores the current validation operation and visual selection.
    pub validation: Option<crate::generated::ValidationSnapshot>,
    /// Retains evaluation details for the matching validation generation.
    pub validation_details: Option<crate::generated::EvaluationDetailPage>,
    /// Tracks the native export computation and its terminal state.
    pub export: Option<ComputeUiState>,
    /// Holds captured launch inputs until preparation settles or is cancelled.
    pub pending_start: Option<PendingStart>,
    /// Prevents duplicate crop cancellation while withdrawal is pending.
    pub(super) cancelling_live_crop: bool,
}

/// Determines how a selected training checkpoint will be used.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ContinuationMode {
    /// Initialize a training run from compatible weights.
    Transfer,
    /// Continue a run using the inspected resumable checkpoint.
    Resume,
}

/// Represents whether inspection has established a checkpoint's supported actions.
#[derive(Debug, Clone, Default)]
pub enum CheckpointCapability {
    /// Indicates that no inspection has been started for the selection.
    #[default]
    Idle,
    /// Waits for admission or a terminal inspection of the selected artifact.
    Pending {
        /// Matches the inspection reply before a generation is known.
        request: Option<u64>,
        /// Binds subsequent inspection events to the admitted generation.
        generation: Option<u64>,
    },
    /// Makes the inspected transfer and resume capabilities available.
    Ready(
        /// Owns the accepted checkpoint identity and permitted uses.
        crate::generated::TrainingCheckpointCapability,
    ),
    /// Marks an unsuccessful, cancelled or inconsistent inspection.
    Failed,
}

/// Keeps checkpoint inspection and continuation decisions bound to training inputs.
#[derive(Debug, Clone)]
pub struct Continuation {
    /// Selects the requested use of inspected weights.
    pub mode: ContinuationMode,
    /// Stores the generated training model key used at binding.
    pub selection: Option<crate::generated::ModelSelectionKey>,
    /// Records the weight path alongside the projected model key.
    pub artifact: Option<String>,
    /// Describes the inspection state for the bound selection.
    pub capability: CheckpointCapability,
    /// Retains an explicit mode choice while both modes remain supported.
    pub mode_chosen: bool,
    /// Requests withdrawal of an outstanding inspection superseded by a selection change.
    pub cancel_needed: bool,
    /// Forces a fresh binding even when the projected key remains unchanged.
    pub refresh_requested: bool,
    /// Buffers inspection evidence that arrived ahead of its admission reply.
    observed: Option<crate::generated::TrainingCheckpointInspection>,
}
impl Default for Continuation {
    /// Start in transfer mode without a bound selection or inspection request.
    fn default() -> Self {
        Self {
            mode: ContinuationMode::Transfer,
            selection: None,
            artifact: None,
            capability: Default::default(),
            mode_chosen: false,
            cancel_needed: false,
            refresh_requested: false,
            observed: None,
        }
    }
}
impl Continuation {
    /// Require matching training inputs and no outstanding refresh request.
    pub fn matches(&self, train: &crate::generated::TrainViewState) -> bool {
        !self.refresh_requested && self.selection_matches(train)
    }
    /// Check the requested continuation mode against model source, training settings and inspected
    /// capability.
    pub fn allows(&self, train: &crate::generated::TrainViewState, mode: ContinuationMode) -> bool {
        if train.modelsource == crate::generated::ModelSelectionSource::Canonical {
            return mode == ContinuationMode::Transfer;
        }
        !train.request.fromscratch
            && self.matches(train)
            && self.checkpoint().is_some_and(|checkpoint| match mode {
                ContinuationMode::Transfer => checkpoint.transferable,
                ContinuationMode::Resume => checkpoint.resumable,
            })
    }
    /// Allow canonical training directly and require an eligible continuation mode for custom
    /// weights.
    pub fn can_start(&self, train: &crate::generated::TrainViewState) -> bool {
        train.modelsource == crate::generated::ModelSelectionSource::Canonical
            || self.allows(train, self.mode)
    }
    /// Borrow the checkpoint only when resume is selected and permitted for these settings.
    pub fn resume_checkpoint(
        &self,
        train: &crate::generated::TrainViewState,
    ) -> Option<&crate::generated::TrainingCheckpointCapability> {
        if self.mode == ContinuationMode::Resume && self.allows(train, self.mode) {
            self.checkpoint()
        } else {
            None
        }
    }
    /// Compare the generated training selection key and exact weight path.
    pub(crate) fn selection_matches(&self, train: &crate::generated::TrainViewState) -> bool {
        self.selection.as_ref() == Some(&crate::generated::project_train_model_key(train))
            && self.artifact.as_deref() == Some(train.request.weightspath.as_str())
    }
    /// Capture the projected key and current weights path for later comparison.
    pub fn bind(&mut self, train: &crate::generated::TrainViewState) {
        self.selection = Some(crate::generated::project_train_model_key(train));
        self.artifact = Some(train.request.weightspath.clone());
    }

    /// Require custom nonempty weights outside training from scratch.
    fn inspectable(train: &crate::generated::TrainViewState) -> bool {
        !train.request.fromscratch
            && train.modelsource == crate::generated::ModelSelectionSource::Custom
            && !train.request.weightspath.is_empty()
    }

    /// Request inspection only for eligible weights with idle capability.
    pub fn needs_inspection(&self, train: &crate::generated::TrainViewState) -> bool {
        Self::inspectable(train) && matches!(self.capability, CheckpointCapability::Idle)
    }

    /// Reconcile the current training selection with any matching native inspection.
    pub fn synchronize(
        &mut self,
        train: &crate::generated::TrainViewState,
        native: Option<&TrainingSnapshot>,
    ) {
        if self.matches(train) {
            return;
        }
        if self.selection.is_some() || self.refresh_requested {
            self.select(train);
            return;
        }
        self.bind(train);
        let Some(native) = native else { return };
        use crate::generated::TrainingInspectionStatus;
        let inspection = &native.inspection;
        if Self::inspectable(train)
            && inspection.path == train.request.weightspath
            && inspection.status != TrainingInspectionStatus::Idle
        {
            self.cancel_needed = false;
            self.admit_inspection(inspection.clone());
        } else if inspection.status == TrainingInspectionStatus::Running {
            self.cancel_needed = true;
        }
    }

    /// Reset mode and inspection state for new inputs while marking pending work for cancellation.
    pub fn select(&mut self, train: &crate::generated::TrainViewState) {
        self.refresh_requested = false;
        self.cancel_needed |= matches!(self.capability, CheckpointCapability::Pending { .. });
        self.bind(train);
        self.capability = CheckpointCapability::Idle;
        self.mode = ContinuationMode::Transfer;
        self.mode_chosen = false;
        self.observed = None;
    }
    /// Borrow the inspected capability only after successful resolution.
    pub fn checkpoint(&self) -> Option<&crate::generated::TrainingCheckpointCapability> {
        if let CheckpointCapability::Ready(value) = &self.capability {
            Some(value)
        } else {
            None
        }
    }
    /// Return the outstanding inspection correlation before admission.
    pub fn request(&self) -> Option<u64> {
        if let CheckpointCapability::Pending { request, .. } = self.capability {
            request
        } else {
            None
        }
    }
    /// Start waiting for an inspection reply and clear the withdrawal flag.
    pub fn begin(&mut self, request: u64) {
        self.cancel_needed = false;
        self.capability = CheckpointCapability::Pending {
            request: Some(request),
            generation: None,
        };
    }
    /// Mark inspection failed only if this correlation owns the pending request.
    pub fn fail(&mut self, correlation: u64) -> bool {
        if self.request() != Some(correlation) {
            return false;
        }
        self.capability = CheckpointCapability::Failed;
        true
    }
    /// Admit an inspection result only for the matching request.
    pub fn reply(
        &mut self,
        correlation: u64,
        value: crate::generated::TrainingCheckpointInspection,
    ) {
        if self.request() != Some(correlation) {
            return;
        }
        self.admit_inspection(value);
    }
    /// Bind the generation and prefer an already observed result from that generation.
    fn admit_inspection(&mut self, value: crate::generated::TrainingCheckpointInspection) {
        self.capability = CheckpointCapability::Pending {
            request: None,
            generation: Some(value.generation),
        };
        let value = self
            .observed
            .take()
            .filter(|observed| observed.generation == value.generation)
            .unwrap_or(value);
        self.observe(value);
    }
    /// Reconcile matching artifact evidence, retaining early results and selecting an allowed mode
    /// on success.
    pub fn observe(&mut self, value: crate::generated::TrainingCheckpointInspection) {
        if self
            .artifact
            .as_ref()
            .is_none_or(|path| *path != value.path)
        {
            return;
        }
        let CheckpointCapability::Pending { generation, .. } = self.capability else {
            return;
        };
        if generation.is_none() {
            if let Some(observed) = self.observed.as_mut() {
                if merge_checkpoint_inspection(observed, value).is_err() {
                    self.capability = CheckpointCapability::Failed;
                }
            } else {
                self.observed = Some(value);
            }
            return;
        }
        if generation != Some(value.generation) {
            return;
        }
        use crate::generated::TrainingInspectionStatus;
        match value.status {
            TrainingInspectionStatus::Ready => {
                if let Some(checkpoint) = value.checkpoint {
                    if !self.mode_chosen || !checkpoint.transferable || !checkpoint.resumable {
                        self.mode = if checkpoint.resumable {
                            ContinuationMode::Resume
                        } else {
                            ContinuationMode::Transfer
                        };
                    }
                    self.capability = CheckpointCapability::Ready(checkpoint);
                } else {
                    self.capability = CheckpointCapability::Failed;
                }
            }
            TrainingInspectionStatus::Failed => self.capability = CheckpointCapability::Failed,
            TrainingInspectionStatus::Cancelled => self.capability = CheckpointCapability::Failed,
            TrainingInspectionStatus::Idle | TrainingInspectionStatus::Running => {}
        }
    }
}

/// Order inspection generations and terminal results independently of training progress, rejecting
/// inconsistent paths. A terminal observation may overtake progress without changing the inspected
/// checkpoint.
pub(super) fn merge_checkpoint_inspection(
    current: &mut crate::generated::TrainingCheckpointInspection,
    value: crate::generated::TrainingCheckpointInspection,
) -> Result<(), UiError> {
    use crate::generated::TrainingInspectionStatus;
    if value.generation < current.generation {
        return Ok(());
    }
    if value.generation == current.generation {
        if value == *current {
            return Ok(());
        }
        if value.path != current.path {
            return Err(UiError::protocol("inconsistent checkpoint inspection path"));
        }
        if value.status == TrainingInspectionStatus::Running {
            return Ok(());
        }
        if current.status != TrainingInspectionStatus::Running {
            return Err(UiError::protocol(
                "inconsistent checkpoint inspection terminal",
            ));
        }
    }
    *current = value;
    Ok(())
}

/// Tracks an outstanding history operation for a selected saved run.
#[derive(Debug, Clone, Copy, Default)]
pub enum HistoryLoad {
    /// Indicates that no saved run read is in flight.
    #[default]
    Idle,
    /// Waits for the selected output directory to open.
    Opening(
        /// Identifies the request allowed to install the opened run.
        u64,
    ),
    /// Waits for a page of metrics for the opened run.
    Paging(
        /// Correlates the history page with its initiating request.
        u64,
    ),
    /// Indicates failure of the selected history operation.
    Failed,
}
/// Coordinates one saved run, its visible metrics and any continuation choice.
#[derive(Debug, Clone)]
pub struct SavedTrainingOutput {
    /// Identifies the selected run directory.
    pub directory: String,
    /// Requires a particular inspected session when restoring history.
    expected_session: Option<String>,
    /// Retains the accepted run metadata once opening succeeds.
    pub run: Option<crate::generated::TrainingOpenedRun>,
    /// Holds the accepted metrics page for the current run generation.
    pub page: Option<crate::generated::TrainingHistoryPage>,
    /// Records which opening or paging operation owns the next response.
    pub load: HistoryLoad,
    /// Indicates that the saved output has been chosen for continuation.
    pub continuation_selected: bool,
}
/// Check that the artifact's immediate parent is the nonempty selected directory.
fn contains_artifact(directory: &str, artifact: &str) -> bool {
    !directory.is_empty()
        && std::path::Path::new(artifact).parent() == Some(std::path::Path::new(directory))
}
impl SavedTrainingOutput {
    /// Match the inspected session and path to the opened run or its directory before opening.
    fn matches_checkpoint(
        &self,
        checkpoint: &crate::generated::TrainingCheckpointCapability,
    ) -> bool {
        !checkpoint.sessionid.is_empty()
            && self.run.as_ref().map_or_else(
                || contains_artifact(&self.directory, &checkpoint.path),
                |opened| {
                    opened.checkpointpath.as_ref() == Some(&checkpoint.path)
                        && opened
                            .run
                            .as_ref()
                            .is_some_and(|run| run.runid == checkpoint.sessionid)
                },
            )
    }

    /// Allow a chosen continuation or a matching resumable checkpoint after history load failure.
    pub(super) fn selection_ready(
        &self,
        train: &crate::generated::TrainViewState,
        continuation: &Continuation,
    ) -> bool {
        self.continuation_selected
            || (matches!(self.load, HistoryLoad::Failed)
                && continuation
                    .resume_checkpoint(train)
                    .is_some_and(|checkpoint| self.matches_checkpoint(checkpoint)))
    }
}
/// Bridges a submitted training start and the first new native generation.
#[derive(Debug, Clone)]
struct TrainingAdmission {
    /// Identifies the generation that must change to confirm a fresh admission.
    prior_generation: Option<u64>,
    /// Restricts continuity to the inspected session when resuming.
    resume_session: Option<String>,
    /// Keeps saved output visible during an eligible preparation.
    show_saved: bool,
}
/// Manages the displayed training history as settings, runs and admissions change.
#[derive(Debug, Clone, Default)]
pub struct TrainingOutput {
    /// Retains the selected historical output independently of whether it is visible.
    saved: Option<SavedTrainingOutput>,
    /// Tracks the transition from saved data to a newly admitted run.
    admission: Option<TrainingAdmission>,
    /// Remembers automatic output selection and the configured root directory.
    settings: Option<(bool, String)>,
    /// Detects changes of learning profile under the same automatic root.
    profile: String,
    /// Tracks the published resume path for the selected profile.
    profile_checkpoint: String,
    /// Distinguishes repeated explicit selections of the same output path.
    dialog_generation: u64,
    /// Preserves a pending history restoration only for the intended weights.
    restore_artifact: Option<String>,
}
impl TrainingOutput {
    /// Check whether the current admission still allows saved output to be shown.
    fn showing_saved(&self) -> bool {
        self.admission.as_ref().is_none_or(|start| start.show_saved)
    }
    /// Borrow visible saved history when present.
    pub fn saved(&self) -> Option<&SavedTrainingOutput> {
        self.saved.as_ref().filter(|_| self.showing_saved())
    }
    /// Borrow saved history mutably only while it owns the display.
    pub fn saved_mut(&mut self) -> Option<&mut SavedTrainingOutput> {
        let showing = self.showing_saved();
        self.saved.as_mut().filter(|_| showing)
    }
    /// Require the supplied correlation to own the visible opening or paging operation.
    fn owned_load(&mut self, correlation: u64) -> Option<&mut SavedTrainingOutput> {
        self.saved_mut().filter(|saved| {
            matches!(saved.load, HistoryLoad::Opening(owned) | HistoryLoad::Paging(owned) if owned == correlation)
        })
    }
    /// Borrow the opened run behind the displayed saved history.
    pub fn run(&self) -> Option<&crate::generated::TrainingOpenedRun> {
        self.saved().and_then(|saved| saved.run.as_ref())
    }
    /// Borrow the current history page for the displayed saved run.
    pub fn page(&self) -> Option<&crate::generated::TrainingHistoryPage> {
        self.saved().and_then(|saved| saved.page.as_ref())
    }
    /// Replace the saved selection and clear prior training admission state.
    pub fn select_saved(&mut self, directory: String) {
        self.admission = None;
        self.saved = Some(SavedTrainingOutput {
            directory,
            expected_session: None,
            run: None,
            page: None,
            load: HistoryLoad::Idle,
            continuation_selected: false,
        });
    }
    /// Reopen the inspected session in its checkpoint directory without changing the output
    /// destination.
    pub fn restore_history(
        &mut self,
        train: &crate::generated::TrainViewState,
        continuation: &Continuation,
    ) -> bool {
        let Some(artifact) = &self.restore_artifact else {
            return false;
        };
        if *artifact != train.request.weightspath {
            self.restore_artifact = None;
        }
        let checkpoint = continuation.resume_checkpoint(train).filter(|checkpoint| {
            self.restore_artifact.is_some() && !checkpoint.sessionid.is_empty()
        });
        if self
            .saved()
            .and_then(|saved| saved.expected_session.as_ref())
            == checkpoint.map(|checkpoint| &checkpoint.sessionid)
        {
            return false;
        }
        if let Some(checkpoint) = checkpoint
            && let Some(directory) = std::path::Path::new(&checkpoint.path)
                .parent()
                .and_then(|path| path.to_str())
                .filter(|path| !path.is_empty())
        {
            self.select_saved(directory.to_owned());
            let saved = self.saved_mut().unwrap();
            saved.expected_session = Some(checkpoint.sessionid.clone());
            saved.continuation_selected = true;
        } else {
            self.live();
        }
        true
    }
    /// Discard saved output so the active run can supply metrics.
    pub fn live(&mut self) {
        self.saved = None;
    }
    /// Return the prior generation while a start awaits native confirmation.
    pub fn pending_generation(&self) -> Option<u64> {
        self.admission
            .as_ref()
            .and_then(|start| start.prior_generation)
    }
    /// Check whether the specified run can supply history during the current admission.
    pub fn can_continue(&self, run: &str) -> bool {
        self.admission
            .as_ref()
            .is_none_or(|start| start.resume_session.as_deref() == Some(run))
    }
    /// Report a display change when submission hides saved output, a new generation arrives or an
    /// abandoned start is released.
    pub fn settle_start(&mut self, generation: u64, preparing: bool, submitted: bool) -> bool {
        let Some(start) = self
            .admission
            .as_mut()
            .filter(|start| start.prior_generation.is_some())
        else {
            return false;
        };
        if Some(generation) != start.prior_generation {
            // Leave the inspected identity in force for the first admitted record.
            start.prior_generation = None;
            start.show_saved = false;
            self.live();
            return true;
        }
        if !preparing && !submitted {
            self.admission = None;
            return true;
        }
        submitted && std::mem::take(&mut start.show_saved)
    }
    /// Capture the launch generation, selected output and possible resume session at training
    /// start.
    pub fn start(
        &mut self,
        train: &crate::generated::TrainViewState,
        dialog_generation: Option<u64>,
        generation: u64,
        resume: Option<&crate::generated::TrainingCheckpointCapability>,
    ) {
        self.remember_selection(train);
        self.restore_artifact = None;
        if let Some(generation) = dialog_generation {
            self.dialog_generation = generation;
        }
        let show_saved = resume.is_some_and(|checkpoint| {
            self.saved().is_some_and(|saved| {
                !matches!(saved.load, HistoryLoad::Failed) && saved.matches_checkpoint(checkpoint)
            })
        });
        if !show_saved
            && let Some(saved) = self.saved_mut()
            && matches!(saved.load, HistoryLoad::Opening(_) | HistoryLoad::Paging(_))
        {
            // Superseded replies must stay retired even if the launch is cancelled.
            saved.load = HistoryLoad::Failed;
        }
        self.admission = Some(TrainingAdmission {
            prior_generation: Some(generation),
            resume_session: resume
                .filter(|checkpoint| !checkpoint.sessionid.is_empty())
                .map(|checkpoint| checkpoint.sessionid.clone()),
            show_saved,
        });
    }
    /// Fail a matching saved history load without disturbing a subsequent request.
    pub fn fail(&mut self, correlation: u64) -> bool {
        let Some(saved) = self.owned_load(correlation) else {
            return false;
        };
        saved.load = HistoryLoad::Failed;
        true
    }
    /// Snapshot the directory choice, learning profile and published checkpoint for change
    /// detection.
    fn remember_selection(&mut self, train: &crate::generated::TrainViewState) {
        self.settings = Some((train.output.automatic, train.output.directory.clone()));
        self.profile.clone_from(&train.learningprofile);
        self.profile_checkpoint
            .clone_from(&train.request.resumepath);
    }
    /// Reconcile output selection after browsing, profile changes or bootstrap and report a changed
    /// choice.
    pub fn synchronize(
        &mut self,
        train: &crate::generated::TrainViewState,
        native: Option<&TrainingSnapshot>,
        browse: Option<u64>,
    ) -> bool {
        let changed = self.settings.as_ref().is_none_or(|(automatic, path)| {
            *automatic != train.output.automatic || *path != train.output.directory
        });
        let explicit = self.settings.is_some()
            && browse.is_some_and(|generation| generation != self.dialog_generation);
        // Profiles share one automatic output root. The profile and its
        // published checkpoint identify a change even when that root is stable.
        let profile_changed = train.output.automatic
            && (self.profile != train.learningprofile
                || (!train.learningprofile.is_empty()
                    && self.profile_checkpoint != train.request.resumepath));
        if !changed && !explicit && !profile_changed {
            return false;
        }
        let bootstrap = self.settings.is_none();
        self.remember_selection(train);
        self.admission = None;
        if let Some(generation) = browse {
            self.dialog_generation = generation;
        }
        let native_live = native.is_some_and(|snapshot| {
            snapshot.activity != crate::generated::TrainingActivity::Idle
                || !snapshot.local.output.directory.is_empty()
                || snapshot.metrics.is_some()
        });
        // Auto and a manual root can both publish in a new child directory.
        // Reopen the inspected session there without editing the destination.
        let request = &train.request;
        let published = request.resumepath == request.weightspath
            && std::path::Path::new(&request.resumepath).starts_with(&train.output.directory);
        self.restore_artifact = (((bootstrap && !native_live)
            || (!bootstrap && profile_changed && !request.resumepath.is_empty()))
            && !request.fromscratch
            && train.modelsource == crate::generated::ModelSelectionSource::Custom
            && !request.weightspath.is_empty()
            && (train.output.automatic
                || published
                || contains_artifact(&train.output.directory, &request.weightspath)))
        .then(|| request.weightspath.clone());
        if self.restore_artifact.is_none()
            && !train.output.automatic
            && !train.output.directory.is_empty()
            && (explicit || !bootstrap || !native_live)
        {
            self.select_saved(train.output.directory.clone());
            // Bootstrap restores chart history independently of the saved model choice.
            self.saved_mut().unwrap().continuation_selected = bootstrap;
        } else {
            self.live();
        }
        true
    }
}

/// Captures a workflow launch so settings settlement can be checked against the user's choice.
#[derive(Debug, Clone)]
pub enum StartInputs {
    /// Carries the training draft and any explicit resume path.
    Train {
        /// Preserves the training options captured before launch preparation.
        settings: crate::generated::TrainViewState,
        /// Identifies the inspected artifact to restore for a resumed run.
        resume_checkpoint: Option<String>,
    },
    /// Keeps validation settings with preview options and inherited dataset context.
    Validate {
        /// Captures the requested validation configuration before normalization.
        settings: crate::generated::ValidateViewState,
        /// Records which training dataset setting supplies an implicit validation path.
        inherited_source: Option<(bool, String)>,
        /// Specifies which validation visuals to produce for the run.
        preview: crate::generated::ValidationRunPreview,
    },
    /// Combines the prediction draft with its effective run request.
    Predict {
        /// Retains original prediction options for matching subsequent drafts.
        settings: crate::generated::PredictViewState,
        /// Contains preview choices and saving limits adjusted to the known population.
        request: crate::generated::PredictWorkflowIntent,
    },
}

impl StartInputs {
    /// Build the run preview and cap the requested saved total by a known compiled population.
    pub fn predict(draft: &crate::generated::PredictViewState, count: Option<u64>) -> Self {
        let mut saving = draft.saving.clone();
        if let Some(count) = count {
            saving.compiledtotal = saving.compiledtotal.min(count);
        }
        Self::Predict {
            settings: draft.clone(),
            request: crate::generated::PredictWorkflowIntent {
                preview: crate::generated::PredictionRunPreview {
                    labels: true,
                    boxes: true,
                    keypoints: draft.showkeypoints,
                    uncertainty: draft.showuncertainty,
                    masks: draft.request.includemasks,
                    confidencethreshold: draft.request.threshold,
                },
                saving,
                compiledpopulation: count.unwrap_or(0),
            },
        }
    }

    /// Capture validation preview and the configured origin of any inferred dataset path.
    pub fn validate(
        settings: &crate::generated::GuiSettingsState,
        preview: crate::generated::ValidationRunPreview,
    ) -> Self {
        Self::Validate {
            settings: settings.workflows.validate.clone(),
            inherited_source: validation_inherited_source(settings)
                .map(|(inferred, path)| (inferred, path.to_owned())),
            preview,
        }
    }

    /// Return the workflow that owns the captured launch.
    pub fn feature(&self) -> FeatureId {
        match self {
            Self::Train { .. } => FeatureId::Train,
            Self::Validate { .. } => FeatureId::Validate,
            Self::Predict { .. } => FeatureId::Predict,
        }
    }

    /// Borrow the resume path for a training continuation only.
    pub fn resume_checkpoint(&self) -> Option<&String> {
        match self {
            Self::Train {
                resume_checkpoint, ..
            } => resume_checkpoint.as_ref(),
            _ => None,
        }
    }

    /// Acknowledgements can normalize the draft, but cannot change a captured launch.
    pub fn refresh(&mut self, draft: &crate::generated::GuiSettingsState) {
        match self {
            Self::Train { settings, .. } => settings.clone_from(&draft.workflows.train),
            Self::Validate {
                settings,
                inherited_source,
                ..
            } => {
                settings.clone_from(&draft.workflows.validate);
                *inherited_source = validation_inherited_source(draft)
                    .map(|(inferred, path)| (inferred, path.to_owned()));
            }
            Self::Predict { settings, .. } => settings.clone_from(&draft.workflows.predict),
        }
    }

    /// Check that current settings still describe the captured launch after normalization.
    pub fn matches(&self, draft: &crate::generated::GuiSettingsState) -> bool {
        match self {
            Self::Train { settings, .. } => settings == &draft.workflows.train,
            Self::Validate {
                settings,
                inherited_source,
                ..
            } => {
                let crate::generated::ValidateViewState {
                    request,
                    output,
                    modelsource,
                    modelinput,
                    display: _,
                } = &draft.workflows.validate;
                request == &settings.request
                    && output == &settings.output
                    && modelsource == &settings.modelsource
                    && modelinput == &settings.modelinput
                    && inherited_source
                        .as_ref()
                        .map(|(inferred, path)| (*inferred, path.as_str()))
                        == validation_inherited_source(draft)
            }
            Self::Predict { settings, .. } => settings == &draft.workflows.predict,
        }
    }
}

/// Track the configured training source for an implicit validation path despite native path
/// materialization.
fn validation_inherited_source(
    settings: &crate::generated::GuiSettingsState,
) -> Option<(bool, &str)> {
    if !settings.workflows.validate.request.compiledpath.is_empty() {
        return None;
    }
    let train = &settings.workflows.train;
    Some((
        train.usecompileddirectorydefaults,
        if train.usecompileddirectorydefaults {
            train.compileddatasetdir.as_str()
        } else {
            train.request.valcompiledpath.as_str()
        },
    ))
}

/// Retains a launch across asynchronous settings and model preparation.
#[derive(Debug, Clone)]
pub struct PendingStart {
    /// Preserves the user's launch choices during settlement.
    pub inputs: StartInputs,
    /// Records the next prerequisite or operation awaiting a reply.
    pub preparation: StartPreparation,
}

impl PendingStart {
    /// Queue restoration for an explicit resume checkpoint and otherwise await ordinary settlement.
    pub(crate) fn new(inputs: StartInputs) -> Self {
        let preparation = if inputs.resume_checkpoint().is_some() {
            StartPreparation::ResumeQueued
        } else {
            StartPreparation::Waiting
        };
        Self {
            inputs,
            preparation,
        }
    }
}

/// Tracks progress and cancellation across workflow launch prerequisites.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StartPreparation {
    /// Waits for queued edits to settle before preparing the model.
    Waiting,
    /// Defers an explicit checkpoint restore until prerequisites settle.
    ResumeQueued,
    /// Tracks an outstanding request to restore training settings.
    Restoring {
        /// Matches the restoration reply to this start.
        correlation: u64,
        /// Remembers withdrawal while a restoration reply is in flight.
        cancelled: bool,
        /// Records the settings revision immediately before restoration.
        prior_revision: u64,
    },
    /// Waits for restored settings to become visible after a successful reply.
    Restored {
        /// Provides the baseline revision for confirming restored settings.
        prior_revision: u64,
    },
    /// Waits for a submitted model selection to be admitted.
    Selecting {
        /// Identifies the preparation request currently awaiting a reply.
        correlation: u64,
        /// Defers cancellation until model selection admission is known.
        cancelled: bool,
    },
    /// Tracks model preparation after admission.
    Active {
        /// Binds preparation to a native model generation.
        generation: u64,
        /// Signals that an admitted preparation should be withdrawn.
        cancelled: bool,
    },
    /// Waits for cancellation of an admitted model preparation.
    Stopping {
        /// Identifies the preparation generation being stopped.
        generation: u64,
        /// Matches the cancellation request to its response.
        correlation: u64,
    },
}

impl StartPreparation {
    /// Report a recorded withdrawal or a stop already in progress.
    pub fn cancelled(self) -> bool {
        matches!(
            self,
            Self::Restoring {
                cancelled: true,
                ..
            } | Self::Selecting {
                cancelled: true,
                ..
            } | Self::Active {
                cancelled: true,
                ..
            } | Self::Stopping { .. }
        )
    }
}

/// Preserves the exact model inputs associated with a preparation command.
#[derive(Debug, Clone, PartialEq)]
pub struct ModelSelectionReceipt {
    /// Identifies the feature that requested model preparation.
    pub workflow: FeatureId,
    /// Detects changes to installed settings after the request.
    pub settings_revision: u64,
    /// Stores the projected model choice to compare with an accepted response.
    pub selection: crate::generated::ModelSettingsProjection,
}

impl Default for WorkflowModel {
    /// Initialize workflow coordination without native snapshots or a pending launch.
    fn default() -> Self {
        Self {
            dataset: None,
            training: None,
            train_continuation: Default::default(),
            output: Default::default(),
            validation: None,
            validation_details: None,
            export: None,
            pending_start: None,
            cancelling_live_crop: false,
        }
    }
}

impl WorkflowModel {
    /// Borrow a pending launch only while waiting for edits or queued restoration.
    pub fn settling_start(&mut self) -> Option<&mut PendingStart> {
        self.pending_start.as_mut().filter(|pending| {
            matches!(
                pending.preparation,
                StartPreparation::Waiting | StartPreparation::ResumeQueued
            )
        })
    }

    /// Read the preparation stage only for the owning workflow.
    pub fn preparation(&self, page: FeatureId) -> Option<StartPreparation> {
        self.pending_start
            .as_ref()
            .filter(|pending| pending.inputs.feature() == page)
            .map(|pending| pending.preparation)
    }

    /// Request cancellation only if the named page owns the launch.
    pub fn cancel_start_for(&mut self, page: FeatureId) -> bool {
        if self.preparation(page).is_none() {
            return false;
        }
        self.cancel_start();
        true
    }

    /// Drop unsubmitted work or mark in-flight preparation for cancellation after settlement.
    pub fn cancel_start(&mut self) {
        let Some(pending) = self.pending_start.as_mut() else {
            return;
        };
        match &mut pending.preparation {
            StartPreparation::Waiting
            | StartPreparation::ResumeQueued
            | StartPreparation::Restored { .. } => self.pending_start = None,
            StartPreparation::Restoring { cancelled, .. } => *cancelled = true,
            StartPreparation::Selecting { cancelled, .. }
            | StartPreparation::Active { cancelled, .. } => *cancelled = true,
            StartPreparation::Stopping { .. } => {}
        }
    }

    /// Advance or retire launch preparation when the corresponding restore or model reply arrives.
    pub fn settle_start_model_reply(
        &mut self,
        correlation: u64,
        reply: &Result<crate::generated::ApplicationReply, crate::protocol::ApplicationError>,
    ) {
        let Some(pending) = self.pending_start.as_mut() else {
            return;
        };
        match pending.preparation {
            StartPreparation::Restoring {
                correlation: owned,
                prior_revision,
                cancelled,
            } if correlation == owned => match reply {
                Ok(crate::generated::ApplicationReply::TrainingPrepareResume(checkpoint))
                    if !cancelled
                        && checkpoint.resumable
                        && pending.inputs.resume_checkpoint() == Some(&checkpoint.path) =>
                {
                    self.train_continuation.capability =
                        CheckpointCapability::Ready(checkpoint.clone());
                    pending.preparation = StartPreparation::Restored { prior_revision };
                }
                _ => {
                    self.pending_start = None;
                }
            },
            StartPreparation::Selecting {
                correlation: owned,
                cancelled,
            } if correlation == owned => match reply {
                Ok(crate::generated::ApplicationReply::ModelSelect(snapshot)) => {
                    pending.preparation = StartPreparation::Active {
                        generation: snapshot.generation,
                        cancelled,
                    };
                }
                _ => {
                    self.pending_start = None;
                }
            },
            StartPreparation::Stopping {
                correlation: owned, ..
            } if correlation == owned => {
                if reply.is_err() {
                    self.pending_start = None;
                }
            }
            _ => {}
        }
    }

    /// Iterate the registered file picker facts applicable to this workflow.
    pub fn dialogs(&self, feature: FeatureId) -> impl Iterator<Item = &'static FileDialogFact> {
        crate::generated::FILE_DIALOGS
            .iter()
            .filter(move |fact| fact.workflows.contains(&feature))
    }
}

use super::{
    ApplicationModel, Observation, PresentationSourceKind, UiError, merge_compute_snapshot,
    merge_live_snapshot,
};

impl crate::generated::DatasetApplicationProjection<UiError> for ApplicationModel {
    /// Install the dataset projection with compile and inspection ordering checks.
    fn project_dataset_snapshot(
        &mut self,
        value: crate::generated::ArtifactUiState,
    ) -> Result<(), UiError> {
        self.install_dataset_snapshot(value).map(|_| ())
    }

    /// Apply dataset progress or a full dataset event to the existing workflow state.
    fn project_dataset_event(&mut self, event: DatasetApplicationEvent) -> Result<(), UiError> {
        match event {
            DatasetApplicationEvent::DatasetProgress(value) => {
                self.install_dataset_progress(value.snapshot)?;
                self.observe_dataset();
            }
            DatasetApplicationEvent::DatasetChanged(value) => {
                self.install_dataset_snapshot(value.snapshot)?;
            }
        }
        Ok(())
    }

    /// Merge dataset command results and propagate inconsistent compile state.
    fn project_dataset_reply(
        &mut self,
        _correlation: u64,
        reply: DatasetApplicationReply,
    ) -> Result<(), UiError> {
        self.install_dataset_snapshot(reply.into_snapshot())?;
        Ok(())
    }
}

impl crate::generated::TrainingApplicationProjection<UiError> for ApplicationModel {
    /// Install the training projection while honoring independent checkpoint inspection progress.
    fn project_training_snapshot(
        &mut self,
        value: crate::generated::TrainingSnapshot,
    ) -> Result<(), UiError> {
        self.install_training_snapshot(value).map(|_| ())
    }

    /// Route training progress and inspection updates to their respective state owners.
    fn project_training_event(&mut self, event: TrainingApplicationEvent) -> Result<(), UiError> {
        match event {
            TrainingApplicationEvent::TrainingProgress(value) => {
                self.install_training_progress(value)?;
            }
            TrainingApplicationEvent::TrainingChanged(value) => {
                self.install_training_snapshot(value.snapshot)?;
            }
            TrainingApplicationEvent::TrainingInspectionChanged(value) => {
                self.install_checkpoint_inspection(value.inspection)?;
            }
        }
        Ok(())
    }

    /// Correlate saved history and checkpoint results before installing training state.
    fn project_training_reply(
        &mut self,
        correlation: u64,
        reply: TrainingApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = match reply {
            TrainingApplicationReply::OpenRun(value) => {
                let output = &mut self.workflow.output;
                let mismatched = value
                    .run
                    .as_ref()
                    .is_some_and(|run| !output.can_continue(&run.runid));
                if let Some(saved) = output.owned_load(correlation)
                    && matches!(saved.load, HistoryLoad::Opening(_))
                {
                    if mismatched
                        || saved.expected_session.as_ref().is_some_and(|session| {
                            value.run.as_ref().is_some_and(|run| run.runid != *session)
                        })
                    {
                        saved.load = HistoryLoad::Failed;
                        return Ok(());
                    }
                    saved.load = HistoryLoad::Idle;
                    saved.run = Some(value);
                    saved.page = None;
                }
                return Ok(());
            }
            TrainingApplicationReply::History(value) => {
                if let Some(saved) = self.workflow.output.owned_load(correlation)
                    && matches!(saved.load, HistoryLoad::Paging(_))
                    && saved
                        .run
                        .as_ref()
                        .is_some_and(|run| run.generation == value.generation)
                {
                    saved.load = HistoryLoad::Idle;
                    saved.page = Some(value);
                }
                return Ok(());
            }
            TrainingApplicationReply::InspectCheckpoint(value) => {
                let installed = self.install_checkpoint_inspection(value.clone());
                self.workflow.train_continuation.reply(correlation, value);
                return installed;
            }
            TrainingApplicationReply::CancelCheckpointInspection(value) => {
                return self.install_checkpoint_inspection(value);
            }
            TrainingApplicationReply::PrepareResume(_) => return Ok(()),
            TrainingApplicationReply::Snapshot(_, snapshot) => snapshot,
        };
        self.install_training_snapshot(snapshot)?;
        Ok(())
    }
}

impl ApplicationModel {
    /// Merge inspection observations and update the selected continuation and its notices.
    fn install_checkpoint_inspection(
        &mut self,
        value: crate::generated::TrainingCheckpointInspection,
    ) -> Result<(), UiError> {
        if let Some(snapshot) = self.workflow.training.as_mut() {
            merge_checkpoint_inspection(&mut snapshot.inspection, value.clone())?;
        }
        self.observe_checkpoint(&value);
        self.workflow.train_continuation.observe(value);
        Ok(())
    }

    /// Merge validation operation and visual changes before reconciling detail and upscale
    /// selection.
    fn install_validation_snapshot(
        &mut self,
        mut value: crate::generated::ValidationSnapshot,
    ) -> Result<(), UiError> {
        let mut installed = true;
        if let Some(current) = self.workflow.validation.as_ref() {
            let samples = super::reduction::compare_revision(
                current.sampleselectionrevision,
                value.sampleselectionrevision,
                || value.matches_sample_selection(current),
                || UiError::protocol("inconsistent Validation sample selection revision"),
            )?;
            let overlay = super::reduction::compare_revision(
                current.overlayselection.revision,
                value.overlayselection.revision,
                || value.overlayselection == current.overlayselection,
                || UiError::protocol("inconsistent Validation overlay selection revision"),
            )?;
            let (operation, outcome) =
                super::reduction::stage_compute_state(&current.operation, value.operation)?;
            installed = outcome != Observation::Stale;
            value.operation = operation;
            value.execution =
                super::reduction::merge_execution_facts(&current.execution, value.execution)?;
            if !installed {
                current.copy_evaluation_to(&mut value);
            }
            if samples == Observation::Stale {
                current.copy_sample_selection_to(&mut value);
            }
            if overlay == Observation::Stale {
                value.overlayselection = current.overlayselection.clone();
            }
        }
        if self
            .workflow
            .validation_details
            .as_ref()
            .is_some_and(|page| page.generation != value.operation.generationfrontier)
        {
            self.workflow.validation_details = None;
        }
        if installed {
            observe_compute(
                &mut self.notices,
                FeatureId::Validate,
                &value.operation.terminal,
            );
        }
        observe_inference_capacity(&mut self.notices, FeatureId::Validate, &value.execution);
        if self.foreground_visual() == Some(PresentationSourceKind::Upscale)
            && let Some(request) = self.requested_upscale.as_ref()
            && request.source.source.kind == PresentationSourceKind::Validation
            && crate::presentation_surface::metadata::offered_for::<
                crate::generated::ValidationImageMetadata,
            >(&request.source)
            .is_none_or(|image| !super::presentation::matching_validation_detail(&value, &image))
        {
            // The previous sample can finish upscaling before a selection or
            // overlay change is published. Draw the new native input before
            // reconciling the viewer against that image.
            self.set_foreground_visual(Some(PresentationSourceKind::Validation));
        }
        self.workflow.validation = Some(value);
        Ok(())
    }
}
impl crate::generated::ValidationApplicationProjection<UiError> for ApplicationModel {
    /// Install a complete validation projection using the shared state checks.
    fn project_validation_snapshot(
        &mut self,
        value: crate::generated::ValidationSnapshot,
    ) -> Result<(), UiError> {
        self.install_validation_snapshot(value)
    }
    /// Apply validation events through the validation snapshot owner.
    fn project_validation_event(
        &mut self,
        event: ValidationApplicationEvent,
    ) -> Result<(), UiError> {
        match event {
            ValidationApplicationEvent::ValidationProgress(value) => {
                self.install_compute_snapshot(FeatureId::Validate, value.operation)?;
            }
            ValidationApplicationEvent::ValidationChanged(value) => {
                self.install_validation_snapshot(value.snapshot)?;
            }
        }
        Ok(())
    }
    /// Accept detail pages only for the current operation generation and merge other validation
    /// replies.
    fn project_validation_reply(
        &mut self,
        _correlation: u64,
        reply: ValidationApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = match reply {
            ValidationApplicationReply::Snapshot(_, snapshot) => snapshot,
            ValidationApplicationReply::Details(page) => {
                if self.workflow.validation.as_ref().is_some_and(|snapshot| {
                    snapshot.operation.generationfrontier == page.generation
                }) {
                    self.workflow.validation_details = Some(page);
                }
                return Ok(());
            }
        };
        self.install_validation_snapshot(snapshot)?;
        Ok(())
    }
}

impl crate::generated::ExportSystemApplicationProjection<UiError> for ApplicationModel {
    /// Install export operation state and update its outcome notice.
    fn project_exportsystem_snapshot(
        &mut self,
        value: crate::generated::ComputeUiState,
    ) -> Result<(), UiError> {
        let observation = merge_compute_snapshot(&mut self.workflow.export, value)?;
        if observation != Observation::Stale {
            observe_compute(
                &mut self.notices,
                FeatureId::Export,
                &self
                    .workflow
                    .export
                    .as_ref()
                    .expect("installed Export snapshot")
                    .terminal,
            );
        }
        Ok(())
    }

    /// Reduce export updates with the same operation ordering used by snapshots.
    fn project_exportsystem_event(
        &mut self,
        event: ExportSystemApplicationEvent,
    ) -> Result<(), UiError> {
        let snapshot = match event {
            ExportSystemApplicationEvent::ComputeProgressEvent(value) => value.snapshot,
            ExportSystemApplicationEvent::ComputeChanged(value) => value.snapshot,
        };
        self.install_compute_snapshot(FeatureId::Export, snapshot)?;
        Ok(())
    }

    /// Apply the export command result to the current computation.
    fn project_exportsystem_reply(
        &mut self,
        _correlation: u64,
        reply: ExportSystemApplicationReply,
    ) -> Result<(), UiError> {
        self.install_compute_snapshot(FeatureId::Export, reply.into_snapshot())?;
        Ok(())
    }
}

impl crate::generated::PredictApplicationProjection<UiError> for ApplicationModel {
    /// Install prediction state while preserving independent progress observations.
    fn project_predict_snapshot(
        &mut self,
        value: crate::generated::PredictSnapshot,
    ) -> Result<(), UiError> {
        self.install_predict_snapshot(value).map(|_| ())
    }

    /// Merge prediction events and update progress, inspection and visual conditions.
    fn project_predict_event(&mut self, event: PredictApplicationEvent) -> Result<(), UiError> {
        match event {
            PredictApplicationEvent::PredictProgress(value) => {
                super::reduction::merge_predict_progress(
                    &mut self.predict_snapshot,
                    value.snapshot,
                )?;
            }
            PredictApplicationEvent::PredictChanged(value) => {
                self.install_predict_snapshot(value.snapshot)?;
            }
            PredictApplicationEvent::PredictFailed(value) => {
                match self.install_predict_snapshot(value.snapshot)? {
                    Observation::Installed | Observation::Current => {
                        if let Some(state) = &self.predict_snapshot {
                            if state.operation.terminal.outcome
                                == crate::generated::ComputeOperationOutcome::Failed
                                && !state.operation.active
                            {
                                self.notices.terminal(
                                    super::notices::Origin::Compute(FeatureId::Predict),
                                    0,
                                    state.operation.terminal.generation,
                                    || Some(super::notices::failure(value.detail)),
                                );
                            } else {
                                self.notices.visual_condition(
                                    super::notices::Origin::PredictionPreview,
                                    state.operation.generationfrontier,
                                    state.previewstatusrevision,
                                    Some(super::notices::warning(
                                        "Prediction preview unavailable",
                                        value.detail,
                                    )),
                                );
                            }
                        }
                    }
                    Observation::Stale => {}
                }
            }
        }
        Ok(())
    }

    /// Merge prediction command results through the full snapshot path.
    fn project_predict_reply(
        &mut self,
        _correlation: u64,
        reply: PredictApplicationReply,
    ) -> Result<(), UiError> {
        self.install_predict_snapshot(reply.into_snapshot())?;
        Ok(())
    }
}

impl ApplicationModel {
    /// Merge collection revisions into installed Live state or retain them until initial
    /// installation.
    fn install_live_collection(
        &mut self,
        collection: crate::generated::LiveCollectionState,
    ) -> Result<(), UiError> {
        let outcome = if let Some(state) = self.live_snapshot.as_mut() {
            super::reduction::merge_record(
                &mut state.collection,
                collection,
                |v| v.revision,
                "Live collection",
            )
        } else {
            super::reduction::merge_observation(
                &mut self.waiting_live_collection,
                collection,
                |v| v.revision,
                "Live collection",
            )
        };
        outcome.map(|_| ())
    }
    /// Report reduced buffering while pacing is limited for the current capture session.
    fn observe_live_pacing(
        notices: &mut super::notices::NoticeStore,
        state: &crate::generated::LiveSnapshot,
    ) {
        notices.owned_condition(
            Origin::LivePacing,
            state.capture.identity.session,
            state.running && state.performance.timing.pacing.limited,
            || warning("Live annotation delay reduced", "Live has limited storage for buffered images. Reduce Smoothing frames or the capture area for a shorter queue."),
        );
    }

    /// Apply newer telemetry to its matching lifecycle or retain the newest future observation.
    fn install_live_telemetry(&mut self, frame: crate::generated::LiveTelemetry) {
        if let Some(state) = self.live_snapshot.as_mut() {
            if frame.lifecyclerevision <= state.lifecyclerevision {
                if frame.lifecyclerevision == state.lifecyclerevision
                    && frame.revision > state.revision
                {
                    let limited = state.performance.timing.pacing.limited;
                    frame.apply_into(state);
                    if limited != state.performance.timing.pacing.limited {
                        Self::observe_live_pacing(&mut self.notices, state);
                    }
                }
                return;
            }
        }
        if self.waiting_live_telemetry.as_ref().is_none_or(|waiting| {
            (frame.lifecyclerevision, frame.revision)
                > (waiting.lifecyclerevision, waiting.revision)
        }) {
            self.waiting_live_telemetry = Some(frame);
        }
    }
    /// Check that the cached row at this index has the exact requested cursor.
    pub(crate) fn has_live_catalog_row(
        &self,
        cursor: &crate::generated::LiveCatalogCursor,
    ) -> bool {
        self.live_catalog_rows
            .get(cursor.row as usize)
            .is_some_and(|row| row.cursor == *cursor)
    }

    /// Offer the next catalog cursor unless already requested or at the pending intent limit.
    pub(crate) fn next_live_catalog_page(&self) -> Option<crate::generated::LiveCatalogCursor> {
        if self.pending.len() >= super::MAX_PENDING_INTENTS
            || self.live_catalog_requested == self.live_catalog_cursor
        {
            return None;
        }
        self.live_catalog_cursor.clone()
    }
    /// Remember the submitted cursor to prevent duplicate page requests.
    pub(crate) fn live_catalog_page_submitted(
        &mut self,
        cursor: crate::generated::LiveCatalogCursor,
    ) {
        self.live_catalog_requested = Some(cursor);
    }
    /// Append only the expected continuation and publish a row when all its fragments arrive.
    fn install_live_catalog_page(&mut self, page: crate::generated::LiveCatalogPage) {
        if self.live_catalog_cursor.as_ref() != Some(&page.cursor) {
            return;
        }
        self.live_catalog_cursor = page.next.clone();
        let complete = page
            .next
            .as_ref()
            .is_none_or(|next| next.row != page.cursor.row);
        if page.cursor.offset == 0 {
            self.live_catalog_partial = Some(page);
        } else if let Some(row) = self.live_catalog_partial.as_mut() {
            row.schema.append_page(page.schema);
            row.next = page.next;
        }
        if complete && let Some(row) = self.live_catalog_partial.take() {
            self.live_catalog_rows.push(row);
        }
    }
    /// Replace the video inventory only with a newer revision.
    fn install_video_devices(&mut self, value: crate::generated::LiveVideoDevicesChanged) {
        if self
            .live_video_devices
            .as_ref()
            .is_none_or(|previous| previous.revision < value.revision)
        {
            self.live_video_devices = Some(value);
        }
    }
}

impl crate::generated::LiveApplicationProjection<UiError> for ApplicationModel {
    /// Install full capture state and reconcile buffered Live observations.
    fn project_live_snapshot(
        &mut self,
        value: crate::generated::LiveSnapshot,
    ) -> Result<(), UiError> {
        self.install_live_snapshot(value).map(|_| ())
    }

    /// Route capture, telemetry, collection and device events to their respective owners.
    fn project_live_event(&mut self, event: LiveApplicationEvent) -> Result<(), UiError> {
        match event {
            LiveApplicationEvent::LiveCollectionChanged(event) => {
                self.install_live_collection(event.collection)?;
            }
            LiveApplicationEvent::LiveTelemetry(frame) => {
                self.install_live_telemetry(frame);
            }
            LiveApplicationEvent::LiveChanged(crate::generated::LiveChanged { snapshot }) => {
                match self.install_live_snapshot(snapshot)? {
                    Observation::Installed => {
                        if self.presentation_model.foreground()
                            == Some(PresentationSourceKind::Live)
                        {
                            self.set_foreground_visual(Some(PresentationSourceKind::Live));
                        }
                    }
                    Observation::Current | Observation::Stale => {}
                }
            }
            LiveApplicationEvent::LiveVideoDevicesChanged(value) => {
                self.install_video_devices(value)
            }
            LiveApplicationEvent::LiveFailed(value) => {
                let generation = value.snapshot.revision;
                match self.install_live_snapshot(value.snapshot)? {
                    Observation::Installed | Observation::Current => {
                        self.notices.terminal(
                            super::notices::Origin::Compute(FeatureId::Live),
                            0,
                            generation,
                            || Some(super::notices::failure(value.detail)),
                        );
                    }
                    Observation::Stale => {}
                }
            }
        }
        Ok(())
    }

    /// Handle device and catalog replies or reconcile crop cancellation against the installed
    /// state.
    fn project_live_reply(
        &mut self,
        _correlation: u64,
        reply: LiveApplicationReply,
    ) -> Result<(), UiError> {
        let (endpoint, snapshot) = match reply {
            LiveApplicationReply::RefreshVideoDevices(value) => {
                self.install_video_devices(value);
                return Ok(());
            }
            LiveApplicationReply::ReadCatalog(page) => {
                self.install_live_catalog_page(page);
                return Ok(());
            }
            LiveApplicationReply::Snapshot(endpoint, snapshot) => (endpoint, snapshot),
        };
        self.install_live_snapshot(snapshot)?;
        if endpoint == crate::generated::ApplicationIntentEndpoint::LiveCancelCropEdit {
            // The event confirming withdrawal can arrive before this reply.
            self.workflow.cancelling_live_crop = self
                .live_snapshot
                .as_ref()
                .is_some_and(|state| state.croppending);
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{ApplicationEvent, ApplicationReply, dispatch_application_reply};

    #[test]
    fn live_policy_acknowledges_the_preview_without_replacing_persisted_preferences() {
        let mut model = super::super::test_support::bootstrapped();
        let persisted = model.settings_snapshot.clone().unwrap();
        let live = &persisted.settingsstate.workflows.live;
        assert_eq!(
            (live.capturecrop.width, live.capturecrop.height),
            (640, 640)
        );
        assert_eq!(
            live.samples.size,
            crate::generated::LiveSaveSize::MatchDataset
        );
        assert_eq!(live.policy.gain, 2.0);
        assert!(persisted.livepolicyversion > 0);
        let mut preview = model.live_snapshot.clone().unwrap();
        preview.revision += 1;
        preview.policyrevision = preview.revision;
        dispatch_application_reply(
            &mut model,
            1,
            ApplicationReply::LiveEditPolicy(preview.clone()),
        )
        .unwrap();
        assert_eq!(model.live_snapshot.as_ref(), Some(&preview));
        assert_eq!(model.settings_snapshot.as_ref(), Some(&persisted));
    }

    #[test]
    fn live_collection_progress_precedes_bootstrap_and_survives_reordered_status() {
        use super::super::test_support::{bootstrapped, collection_progress};
        use crate::generated::{LiveApplicationProjection, LiveCollectionChanged};
        let mut model = bootstrapped();
        let snapshot = model.live_snapshot.take().unwrap();
        let progress = collection_progress(&snapshot, 7);
        model
            .project_live_event(LiveApplicationEvent::LiveCollectionChanged(
                LiveCollectionChanged {
                    collection: progress.clone(),
                },
            ))
            .unwrap();
        model.install_live_snapshot(snapshot.clone()).unwrap();
        assert_eq!(model.live_snapshot.as_ref().unwrap().collection, progress);

        let mut later = snapshot.clone();
        later.revision += 1;
        model.install_live_snapshot(later.clone()).unwrap();
        let mut drained = snapshot;
        drained.collection = collection_progress(model.live_snapshot.as_ref().unwrap(), 8);
        model.install_live_snapshot(drained.clone()).unwrap();
        let live = model.live_snapshot.as_ref().unwrap();
        assert_eq!(live.revision, later.revision);
        assert_eq!(live.collection, drained.collection);
    }

    #[test]
    fn pacing_capacity_notices_follow_actual_display_telemetry() {
        use crate::generated::LiveTelemetry;
        let mut model = super::super::test_support::bootstrapped();
        let state = model.live_snapshot.as_mut().unwrap();
        state.running = true;
        let mut frame = LiveTelemetry::from(&*state);
        let mut send = |limited| {
            frame.revision += 1;
            frame.performance.timing.pacing.limited = limited;
            model.reduce_event(ApplicationEvent::LiveLiveTelemetry(frame.clone()));
            let notice = model.notices.latest().unwrap();
            assert_eq!(notice.origin, Origin::LivePacing);
            notice.id
        };
        let first = send(true);
        assert_eq!(send(true), first);
        send(false);
        assert_ne!(send(true), first);
    }

    #[test]
    fn following_capacity_recovery_clears_the_drawn_error_across_compact_frames() {
        use crate::generated::{LiveChanged, LiveFailed, LiveHoldPhase, LiveTelemetry};
        let mut model = super::super::test_support::bootstrapped();
        let mut failure = model.live_snapshot.clone().unwrap();
        failure.running = true;
        failure.revision += 1;
        failure.lifecyclerevision = failure.revision;
        failure.modelphase = crate::generated::LiveModelPhase::Ready;
        failure.viewfailure = "Live candidate storage occupied".into();
        assert_eq!(failure.hold, LiveHoldPhase::Following);
        model.reduce_event(ApplicationEvent::LiveLiveFailed(LiveFailed {
            detail: failure.viewfailure.clone(),
            snapshot: failure.clone(),
        }));
        let mut progress = LiveTelemetry::from(&failure);
        progress.revision += 1;
        progress.performance.inferencesamples += 1;
        model.reduce_event(ApplicationEvent::LiveLiveTelemetry(progress.clone()));
        let installed = model.live_snapshot.as_ref().unwrap();
        assert_eq!(installed.viewfailure, failure.viewfailure);
        assert_eq!(installed.performance, progress.performance);

        let mut recovered = installed.clone();
        recovered.revision += 1;
        recovered.lifecyclerevision = recovered.revision;
        recovered.completedframes += 1;
        recovered.viewfailure.clear();
        let mut next = LiveTelemetry::from(&recovered);
        next.revision += 1;
        next.completedframes += 1;
        model.reduce_event(ApplicationEvent::LiveLiveTelemetry(next.clone()));
        assert_eq!(
            model.live_snapshot.as_ref().unwrap().viewfailure,
            failure.viewfailure
        );
        model.reduce_event(ApplicationEvent::LiveLiveChanged(LiveChanged {
            snapshot: recovered.clone(),
        }));
        let installed = model.live_snapshot.as_ref().unwrap();
        assert!(installed.viewfailure.is_empty());
        assert_eq!(installed.revision, next.revision);
        assert_eq!(installed.completedframes, next.completedframes);
        assert_eq!(installed.modelphase, failure.modelphase);
        assert_eq!(installed.hold, failure.hold);
    }

    #[test]
    fn future_telemetry_is_coalesced_by_lifecycle_and_scoped_to_its_peer() {
        use crate::generated::LiveTelemetry;
        for replaced in [false, true] {
            let mut model = super::super::test_support::bootstrapped();
            let mut latest = model.live_snapshot.clone().unwrap();
            latest.revision += 10;
            latest.lifecyclerevision = latest.revision;
            let mut next = LiveTelemetry::from(&latest);
            next.revision += 2;
            next.completedframes = 80;
            model.install_live_telemetry(next.clone());
            let mut old = next.clone();
            old.revision -= 1;
            old.completedframes = 40;
            model.install_live_telemetry(old.clone());
            old.lifecyclerevision -= 1;
            model.install_live_telemetry(old);
            if replaced {
                model.clear_peer_state();
            }
            model.install_live_snapshot(latest.clone()).unwrap();
            let installed = model.live_snapshot.as_ref().unwrap();
            assert_eq!(
                installed.completedframes,
                if replaced {
                    latest.completedframes
                } else {
                    next.completedframes
                }
            );
            assert_eq!(
                installed.revision,
                if replaced {
                    latest.revision
                } else {
                    next.revision
                }
            );
            assert!(model.waiting_live_telemetry.is_none());
        }
    }

    #[test]
    fn live_reconnect_hydrates_only_the_current_catalog_and_frame_lifecycle() {
        use crate::generated::{ClassKeypointSchema, LiveCatalogPage};
        let mut model = super::super::test_support::bootstrapped();
        let mut ready = model.live_snapshot.clone().unwrap();
        ready.revision += 1;
        ready.lifecyclerevision = ready.revision;
        ready.catalog.revision = 3;
        ready.catalog.rows = 1;
        model.install_live_snapshot(ready.clone()).unwrap();
        use super::super::{MAX_PENDING_INTENTS, PendingDetail, PendingRequest};
        for id in 1..=MAX_PENDING_INTENTS as u64 {
            model.pending.insert(
                id,
                PendingRequest {
                    endpoint: crate::generated::ApplicationIntentEndpoint::DatasetStop,
                    detail: PendingDetail::None,
                },
            );
        }
        assert!(model.next_live_catalog_page().is_none());
        model.abandon_intent(1);
        let first = model.next_live_catalog_page().unwrap();
        assert_eq!(model.next_live_catalog_page(), Some(first.clone()));
        model.live_catalog_page_submitted(first.clone());
        assert!(model.next_live_catalog_page().is_none());
        let mut last = None;
        for offset in (0..256).step_by(16) {
            let mut cursor = first.clone();
            cursor.offset = offset;
            let next = (offset < 240).then(|| {
                let mut next = cursor.clone();
                next.offset += 16;
                next
            });
            let page = LiveCatalogPage {
                slotmask: 1,
                cursor: cursor.clone(),
                next,
                key: None,
                color: None,
                schema: ClassKeypointSchema {
                    names: (offset..offset + 16)
                        .map(|i| format!("joint-{i:03}{}", "x".repeat(247)))
                        .collect(),
                    skeleton: vec![],
                    horizontalflip: vec![],
                    okssigmas: vec![],
                },
            };
            if offset != 0 {
                assert_eq!(model.next_live_catalog_page(), Some(cursor.clone()));
                model.live_catalog_page_submitted(cursor);
            }
            assert!(model.live_catalog_rows.is_empty());
            model.install_live_catalog_page(page.clone());
            last = Some(page);
        }
        assert_eq!(model.live_catalog_rows[0].schema.names.len(), 256);
        let page = last.unwrap();
        let mut reconnect = super::super::test_support::bootstrap_snapshots();
        for snapshot in &mut reconnect {
            if let crate::generated::ApplicationSnapshot::Live(live) = snapshot {
                *live = ready.clone();
            }
        }
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, reconnect)
            .unwrap();
        assert!(model.live_catalog_rows.is_empty());
        assert_eq!(model.next_live_catalog_page(), Some(first.clone()));
        model.live_catalog_page_submitted(first.clone());
        // The outstanding receipt remains blocked on a server error. A new
        // catalog or bootstrap owns a fresh cursor even if an old reply arrives.
        let request = model
            .begin_intent(crate::generated::ApplicationIntentEndpoint::LiveReadCatalog)
            .unwrap();
        model.reduce_reply(
            request,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Busy,
                detail: "Live catalog revision expired".into(),
            }),
        );
        assert!(model.notices.is_empty());
        assert!(!model.has_pending(crate::generated::ApplicationIntentEndpoint::LiveReadCatalog));
        assert!(model.next_live_catalog_page().is_none());
        let mut later = ready.clone();
        later.revision += 3;
        later.lifecyclerevision = later.revision;
        later.catalog.revision += 1;
        let mut frame = crate::generated::LiveTelemetry::from(&later);
        frame.revision += 1;
        frame.completedframes = 15;
        model.install_live_telemetry(frame.clone());
        assert_eq!(model.live_snapshot.as_ref(), Some(&ready));
        model.install_live_snapshot(later.clone()).unwrap();
        model.install_live_catalog_page(page);
        assert!(model.live_catalog_rows.is_empty());
        assert_eq!(
            model.live_snapshot.as_ref().unwrap().revision,
            frame.revision
        );
        assert_eq!(
            model.live_snapshot.as_ref().unwrap().completedframes,
            frame.completedframes
        );
        model.install_live_telemetry(frame);
        assert_eq!(model.live_snapshot.as_ref().unwrap().completedframes, 15);
    }

    #[test]
    fn validation_start_tracks_only_its_effective_dataset_source() {
        let mut settings = crate::view::settings::installed_settings_model()
            .draft
            .unwrap();
        settings.workflows.validate.request.compiledpath.clear();
        let inherited =
            crate::view_model::test_support::pending_start(&settings, FeatureId::Validate).inputs;
        settings.workflows.validate.display.confidencethreshold += 0.01;
        assert!(inherited.matches(&settings));
        settings.workflows.train.request.valcompiledpath = "/normalized/val.bin".into();
        assert!(inherited.matches(&settings));
        settings.workflows.train.compileddatasetdir = "/new-source".into();
        assert!(!inherited.matches(&settings));
        settings.workflows.train.usecompileddirectorydefaults = false;
        let manual =
            crate::view_model::test_support::pending_start(&settings, FeatureId::Validate).inputs;
        settings.workflows.train.request.valcompiledpath = "/another.bin".into();
        assert!(!manual.matches(&settings));
        settings.workflows.validate.request.compiledpath = "/independent.bin".into();
        let explicit =
            crate::view_model::test_support::pending_start(&settings, FeatureId::Validate).inputs;
        settings.workflows.train.usecompileddirectorydefaults = true;
        settings.workflows.train.compileddatasetdir = "/unrelated".into();
        assert!(explicit.matches(&settings));
        settings.workflows.validate.request.compiledpath.clear();
        assert!(!explicit.matches(&settings));
    }

    #[test]
    fn generated_catalog_and_dialog_facts_drive_workflow_availability() {
        assert!(!crate::generated::RFDETR_PRESET_CATALOG.is_empty());
        let model = WorkflowModel::default();
        assert!(
            model
                .dialogs(crate::generated::FeatureId::Train)
                .any(|dialog| dialog.stable_field_id != 0)
        );
        assert_eq!(
            crate::generated::FEATURE_ID_VALUES.len(),
            crate::view::navigation::order().len()
        );
    }

    #[test]
    fn model_selection_receipt_names_the_workflow_and_current_settings_revision() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = model.settings_snapshot.take().unwrap();
        let mut draft = settings.settingsstate.clone();
        assert!(
            model
                .model_selection_receipt(FeatureId::Predict, &draft)
                .is_none()
        );
        settings.revision += 1;
        model.install_settings_snapshot(settings.clone()).unwrap();
        draft.workflows.predict.request.presetname = "receipt-draft".into();
        let receipt = model
            .model_selection_receipt(FeatureId::Predict, &draft)
            .unwrap();
        assert_eq!(receipt.selection.key.preset, "receipt-draft");
        assert_eq!(receipt.workflow, FeatureId::Predict);
        assert_eq!(receipt.settings_revision, settings.revision);
    }
}

#[cfg(test)]
mod validation_tests {
    use super::*;
    use crate::generated::{
        ApplicationIntentEndpoint, ApplicationReply, ValidationApplicationProjection,
        ValidationChanged, ValidationProgress, dispatch_application_reply,
    };
    #[test]
    fn validation_keeps_sample_selection_generation_independent_and_rejects_old_detail_pages() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut current = model.workflow.validation.clone().unwrap();
        current.operation.generationfrontier = 2;
        current.operation.progress.sequence = 1;
        current.sampleselectionrevision = 7;
        current.contentidentity = 11;
        current.sampleidentities[0].generation = 2;
        current.sampleavailable[0] = true;
        model
            .project_validation_event(ValidationApplicationEvent::ValidationChanged(
                ValidationChanged {
                    snapshot: current.clone(),
                },
            ))
            .unwrap();
        let mut old = current.clone();
        old.operation.generationfrontier = 1;
        old.sampleselectionrevision = 8;
        model
            .project_validation_event(ValidationApplicationEvent::ValidationChanged(
                ValidationChanged { snapshot: old },
            ))
            .unwrap();
        let installed = model.workflow.validation.as_ref().unwrap();
        assert_eq!(installed.operation.generationfrontier, 2);
        assert_eq!(installed.sampleselectionrevision, 8);
        let mut progress = current.operation.clone();
        progress.progress.sequence = 2;
        model
            .project_validation_event(ValidationApplicationEvent::ValidationProgress(
                ValidationProgress {
                    operation: progress,
                },
            ))
            .unwrap();
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().contentidentity,
            11
        );
        model
            .project_validation_reply(
                1,
                ValidationApplicationReply::Details(crate::generated::EvaluationDetailPage {
                    generation: 1,
                    total: 0,
                    offset: 0,
                    rows: vec![],
                }),
            )
            .unwrap();
        assert!(model.workflow.validation_details.is_none());
        model
            .project_validation_reply(
                2,
                ValidationApplicationReply::Details(crate::generated::EvaluationDetailPage {
                    generation: 2,
                    total: 0,
                    offset: 0,
                    rows: vec![],
                }),
            )
            .unwrap();
        assert!(model.workflow.validation_details.is_some());
        let retained = model.workflow.validation_details.clone();
        let mut settings = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
                _ => None,
            })
            .unwrap();
        settings.revision += 1;
        settings
            .settingsstate
            .workflows
            .validate
            .request
            .compiledpath = "/later/input.bin".into();
        model.install_settings_snapshot(settings).unwrap();
        assert_eq!(model.workflow.validation_details, retained);
    }
    #[test]
    fn validation_overlay_selection_settles_independently_from_physical_publication() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut snapshot = model.workflow.validation.clone().unwrap();
        snapshot.sampleselectionrevision = 4;
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        let applied = snapshot.overlays.clone();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ValidationSetOverlays)
            .unwrap();
        model.reduce_reply(
            correlation,
            Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Failed,
                detail: "overlay admission refused".into(),
            }),
        );
        assert!(!model.has_pending(ApplicationIntentEndpoint::ValidationSetOverlays));
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlayselection,
            snapshot.overlayselection
        );
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::ValidationSetOverlays)
            .unwrap();
        model.abandon_intent(correlation);
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlayselection,
            snapshot.overlayselection
        );
        snapshot.overlayselection.revision += 1;
        snapshot.overlayselection.value.groundtruthlayer = false;
        dispatch_application_reply(
            &mut model,
            11,
            ApplicationReply::ValidationSetOverlays(snapshot.clone()),
        )
        .unwrap();
        let selected = model.workflow.validation.as_ref().unwrap();
        assert_eq!(selected.overlays, applied);
        assert!(!selected.overlayselection.value.groundtruthlayer);
        // A late reply for an older selection cannot undo a superseding target.
        let older = snapshot.clone();
        snapshot.overlayselection.revision += 1;
        snapshot.overlayselection.value.predictionlayer = false;
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        dispatch_application_reply(
            &mut model,
            11,
            ApplicationReply::ValidationSetOverlays(older),
        )
        .unwrap();
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlayselection,
            snapshot.overlayselection
        );
        // Refused rendering restores the applied target without inventing a frame.
        snapshot.overlayselection.revision += 1;
        snapshot.overlayselection.value = applied.clone();
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        assert_eq!(
            model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .sampleselectionrevision,
            4
        );
        assert_eq!(
            model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .overlayselection
                .value,
            applied
        );
        snapshot.overlayselection.revision += 1;
        snapshot.overlayselection.value.predictionlayer = false;
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        snapshot.overlays = snapshot.overlayselection.value.clone();
        snapshot.sampleselectionrevision += 1;
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlays,
            snapshot.overlayselection.value
        );
        // Disconnect retains the settled native facts; the next complete
        // bootstrap replaces them authoritatively, including lower revisions.
        model.peer_disconnected(UiError::transport("reconnect"));
        assert_eq!(model.workflow.validation.as_ref(), Some(&snapshot));
        let bootstrap = crate::view_model::test_support::bootstrapped()
            .workflow
            .validation
            .unwrap();
        model
            .install_bootstrap(
                crate::generated::SCHEMA_FINGERPRINT,
                crate::generated::application_snapshot_defaults()
                    .unwrap()
                    .into_iter()
                    .map(|default| default.value)
                    .collect(),
            )
            .unwrap();
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlayselection,
            bootstrap.overlayselection
        );
    }

    #[test]
    fn validation_capacity_is_logical_stable_and_observed_once() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut value = model.workflow.validation.clone().unwrap();
        value.operation.generationfrontier = 3;
        value.execution.operationgeneration = 3;
        value.execution.configuredcapacity = 4;
        value.execution.admittedcapacity = 1;
        value.execution.limitation = crate::generated::ExecutionLimitation::SourceCapacity;
        let frame = value.sampleselectionrevision;
        model.install_validation_snapshot(value.clone()).unwrap();
        let notices = model.notices.len();
        assert!(notices > 0);
        model.install_validation_snapshot(value.clone()).unwrap();
        assert_eq!(model.notices.len(), notices);
        let admitted = value.execution.clone();
        value.execution.admittedcapacity = 0;
        model.install_validation_snapshot(value.clone()).unwrap();
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().execution,
            admitted
        );
        assert_eq!(
            model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .sampleselectionrevision,
            frame
        );
        value.execution.admittedcapacity = 2;
        assert!(model.install_validation_snapshot(value).is_err());
        let mut bootstrap = super::super::notices::NoticeStore::default();
        bootstrap.begin_bootstrap();
        observe_inference_capacity(&mut bootstrap, FeatureId::Validate, &admitted);
        bootstrap.end_bootstrap();
        observe_inference_capacity(&mut bootstrap, FeatureId::Validate, &admitted);
        assert_eq!(bootstrap.len(), 0);
        let mut pending_bootstrap = super::super::notices::NoticeStore::default();
        let mut pending = admitted.clone();
        pending.admittedcapacity = 0;
        pending_bootstrap.begin_bootstrap();
        observe_inference_capacity(&mut pending_bootstrap, FeatureId::Validate, &pending);
        pending_bootstrap.end_bootstrap();
        observe_inference_capacity(&mut pending_bootstrap, FeatureId::Validate, &admitted);
        assert_eq!(pending_bootstrap.len(), 1);
    }

    #[test]
    fn validation_equal_selection_revisions_require_identical_committed_selection() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut baseline = model.workflow.validation.clone().unwrap();
        baseline.sampleselectionrevision = 9;
        baseline.operation.generationfrontier = 3;
        baseline.contentidentity = 17;
        model.install_validation_snapshot(baseline.clone()).unwrap();
        let mut progress = baseline.clone();
        progress.operation.progress.sequence = 1;
        progress.deployment = Some(crate::generated::DeploymentArtifactFact {
            version: 1,
            precision: crate::generated::DeploymentPrecision::Float16,
            recipe: "selected deployment".into(),
            calibrationsha256: String::new(),
            preprocessing: String::new(),
            calibrationrows: 0,
            sourcesha256: String::new(),
        });
        model.install_validation_snapshot(progress.clone()).unwrap();
        assert_eq!(
            model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .operation
                .progress
                .sequence,
            1
        );
        for mutation in 0..6 {
            let mut conflict = progress.clone();
            match mutation {
                0 => conflict.selected = Some(conflict.sampleidentities[0].clone()),
                1 => conflict.contentidentity += 1,
                2 => conflict.detail = !conflict.detail,
                3 => conflict.sampleidentities[0].datasetindex += 1,
                4 => conflict.sampleavailable[0] = !conflict.sampleavailable[0],
                _ => conflict.overlays.groundtruthmasks = !conflict.overlays.groundtruthmasks,
            }
            assert!(model.install_validation_snapshot(conflict).is_err());
            assert_eq!(model.workflow.validation.as_ref().unwrap(), &progress);
        }
        let mut older = progress.clone();
        older.sampleselectionrevision -= 1;
        older.contentidentity += 1;
        older.detail = !older.detail;
        older.sampleidentities[0].datasetindex += 1;
        older.selected = Some(older.sampleidentities[0].clone());
        older.sampleavailable[0] = !older.sampleavailable[0];
        older.overlayselection.revision += 1;
        older.overlayselection.value.groundtruthmasks =
            !older.overlayselection.value.groundtruthmasks;
        older.metrics = Some(crate::view::metrics::tests::evaluation());
        older.detailrows = 12;
        older.overlays.predictionboxes = !older.overlays.predictionboxes;
        older.operation.progress.sequence = 2;
        older.deployment.as_mut().unwrap().precision =
            crate::generated::DeploymentPrecision::Float32;
        let deployment = older.deployment.clone();
        let metrics = older.metrics.clone();
        let requested = older.overlayselection.clone();
        model.install_validation_snapshot(older).unwrap();
        let installed = model.workflow.validation.as_ref().unwrap();
        assert_eq!(
            installed.sampleselectionrevision,
            baseline.sampleselectionrevision
        );
        assert_eq!(installed.contentidentity, baseline.contentidentity);
        assert_eq!(installed.overlays, baseline.overlays);
        assert_eq!(installed.detail, baseline.detail);
        assert_eq!(installed.selected, baseline.selected);
        assert_eq!(installed.sampleidentities, baseline.sampleidentities);
        assert_eq!(installed.sampleavailable, baseline.sampleavailable);
        assert_eq!(installed.overlayselection, requested);
        assert_eq!(installed.metrics, metrics);
        assert_eq!(installed.detailrows, 12);
        assert_eq!(installed.operation.progress.sequence, 2);
        assert_eq!(installed.deployment, deployment);
        let mut newer = baseline.clone();
        newer.sampleselectionrevision += 1;
        newer.operation.generationfrontier -= 1;
        newer.overlayselection.revision = requested.revision + 1;
        newer.overlays.predictionboxes = !newer.overlays.predictionboxes;
        model.install_validation_snapshot(newer.clone()).unwrap();
        let installed = model.workflow.validation.as_ref().unwrap();
        assert_eq!(installed.metrics, metrics);
        assert_eq!(installed.detailrows, 12);
        assert_eq!(installed.overlayselection, newer.overlayselection);
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().deployment,
            deployment
        );
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().overlays,
            newer.overlays
        );
        assert_eq!(
            model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .operation
                .generationfrontier,
            3
        );
    }
}

#[cfg(test)]
mod training_history_tests {
    use super::*;
    use crate::generated::{
        TrainingApplicationProjection, TrainingCheckpointInspection, TrainingInspectionStatus,
    };

    fn inspect(path: &str, generation: u64, resumable: bool) -> TrainingCheckpointInspection {
        TrainingCheckpointInspection {
            generation,
            path: path.into(),
            status: TrainingInspectionStatus::Ready,
            error: String::new(),
            checkpoint: Some(crate::generated::TrainingCheckpointCapability {
                resumeerror: String::new(),
                encoderpretraining: None,
                path: path.into(),
                resumable,
                transferable: true,
                sessionid: if resumable {
                    "saved".into()
                } else {
                    String::new()
                },
            }),
        }
    }

    #[test]
    fn checkpoint_capability_waits_for_matching_receipt_and_native_completion() {
        for resumable in [false, true] {
            for event_first in [false, true] {
                let mut model = crate::view_model::test_support::bootstrapped();
                let mut before = model.workflow.training.clone();
                let mut train = model
                    .settings_snapshot
                    .as_ref()
                    .unwrap()
                    .settingsstate
                    .workflows
                    .train
                    .clone();
                train.modelsource = crate::generated::ModelSelectionSource::Custom;
                train.request.weightspath = "/run/checkpoint.pt".into();
                model.workflow.train_continuation.select(&train);
                model.workflow.train_continuation.begin(1);
                let mut ready = inspect(&train.request.weightspath, 9, resumable);
                if resumable {
                    ready.checkpoint.as_mut().unwrap().path = "/run/session.json".into();
                }
                let mut running = ready.clone();
                running.status = TrainingInspectionStatus::Running;
                running.checkpoint = None;
                if event_first {
                    model
                        .project_training_event(
                            TrainingApplicationEvent::TrainingInspectionChanged(
                                crate::generated::TrainingInspectionChanged {
                                    inspection: ready.clone(),
                                },
                            ),
                        )
                        .unwrap();
                }
                assert!(model.workflow.train_continuation.checkpoint().is_none());
                model
                    .project_training_reply(1, TrainingApplicationReply::InspectCheckpoint(running))
                    .unwrap();
                if !event_first {
                    assert!(model.workflow.train_continuation.checkpoint().is_none());
                    model
                        .project_training_event(
                            TrainingApplicationEvent::TrainingInspectionChanged(
                                crate::generated::TrainingInspectionChanged {
                                    inspection: ready.clone(),
                                },
                            ),
                        )
                        .unwrap();
                }
                let checkpoint = model.workflow.train_continuation.checkpoint().unwrap();
                assert_eq!(Some(checkpoint), ready.checkpoint.as_ref());
                assert_eq!(checkpoint.sessionid, if resumable { "saved" } else { "" });
                assert_eq!(
                    model.workflow.train_continuation.mode,
                    if resumable {
                        ContinuationMode::Resume
                    } else {
                        ContinuationMode::Transfer
                    }
                );
                model
                    .project_training_reply(
                        2,
                        TrainingApplicationReply::PrepareResume(ready.checkpoint.clone().unwrap()),
                    )
                    .unwrap();
                assert!(model.workflow.pending_start.is_none());
                before.as_mut().unwrap().inspection = ready;
                assert_eq!(model.workflow.training, before);
                assert!(model.notices.is_empty());
            }
        }
    }

    #[test]
    fn training_progress_and_snapshot_do_not_roll_back_independent_inspection() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut training = model.workflow.training.clone().unwrap();
        training.revision += 1;
        model.project_training_snapshot(training.clone()).unwrap();
        let ready = inspect("/run/checkpoint.pt", 3, true);
        model
            .project_training_event(TrainingApplicationEvent::TrainingInspectionChanged(
                crate::generated::TrainingInspectionChanged {
                    inspection: ready.clone(),
                },
            ))
            .unwrap();
        // The runtime snapshot may have been captured before the inspection event.
        model.project_training_snapshot(training.clone()).unwrap();
        training.inspection = ready.clone();
        model.project_training_snapshot(training).unwrap();
        assert_eq!(model.workflow.training.as_ref().unwrap().inspection, ready);
        assert!(model.notices.is_empty());
    }

    #[test]
    fn replaced_inspection_failure_and_user_mode_are_settled_explicitly() {
        let mut selection = Continuation::default();
        let mut train = crate::view_model::test_support::bootstrapped()
            .settings_snapshot
            .unwrap()
            .settingsstate
            .workflows
            .train;
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = "/one.pt".into();
        selection.select(&train);
        selection.begin(1);
        train.request.weightspath = "/two.pt".into();
        selection.select(&train);
        selection.begin(2);
        selection.reply(1, inspect("/one.pt", 1, true));
        selection.observe(inspect("/one.pt", 1, true));
        assert!(selection.checkpoint().is_none());
        assert!(!selection.fail(1));
        assert!(selection.fail(2));
        assert!(matches!(selection.capability, CheckpointCapability::Failed));
        assert!(selection.request().is_none());
        assert!(selection.checkpoint().is_none());
        selection.begin(3);
        selection.mode = ContinuationMode::Transfer;
        selection.mode_chosen = true;
        selection.reply(3, inspect("/two.pt", 3, true));
        assert_eq!(selection.mode, ContinuationMode::Transfer);
        selection.begin(4);
        let mut manifest = inspect("/two.pt", 4, true);
        manifest.checkpoint.as_mut().unwrap().transferable = false;
        selection.reply(4, manifest);
        assert_eq!(selection.mode, ContinuationMode::Resume);
        assert_eq!(selection.checkpoint().unwrap().sessionid, "saved");
        assert!(!selection.allows(&train, ContinuationMode::Transfer));
    }

    #[test]
    fn bootstrap_prefers_active_or_retained_live_output_and_explicit_browse_selects_saved() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut train = model
            .settings_snapshot
            .unwrap()
            .settingsstate
            .workflows
            .train;
        train.output.automatic = false;
        train.output.directory = "/configured".into();
        for active in [false, true] {
            let mut snapshot = model.workflow.training.clone().unwrap();
            snapshot.local.output.directory = "/configured/run-0002".into();
            if active {
                snapshot.activity = crate::generated::TrainingActivity::Local;
            }
            let mut output = TrainingOutput::default();
            // An old accepted dialog in bootstrap is not a new user selection.
            assert!(output.synchronize(&train, Some(&snapshot), Some(4)));
            assert!(output.saved().is_none());
            assert!(!output.synchronize(&train, Some(&snapshot), Some(4)));
            assert!(output.synchronize(&train, Some(&snapshot), Some(5)));
            assert_eq!(output.saved().unwrap().directory, "/configured");
            assert!(!output.synchronize(&train, Some(&snapshot), Some(5)));
        }
        let mut output = TrainingOutput::default();
        output.synchronize(&train, model.workflow.training.as_ref(), None);
        assert_eq!(output.saved().unwrap().directory, "/configured");
        assert!(output.saved().unwrap().continuation_selected);
        train.request.fromscratch = true;
        let mut scratch = TrainingOutput::default();
        scratch.synchronize(&train, model.workflow.training.as_ref(), None);
        assert!(scratch.saved().unwrap().continuation_selected);
        train.request.fromscratch = false;
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = "/recent/custom.pt".into();
        let mut restored = TrainingOutput::default();
        assert!(restored.synchronize(&train, model.workflow.training.as_ref(), Some(4)));
        assert!(restored.saved().unwrap().continuation_selected);
        assert!(restored.synchronize(&train, model.workflow.training.as_ref(), Some(5)));
        assert!(!restored.saved().unwrap().continuation_selected);

        // A manual root can contain an automatically reserved run. Opening
        // its remembered session must not replace the root or a later Browse.
        train.request.weightspath = "/configured/run-0002/session.json".into();
        train.request.resumepath = train.request.weightspath.clone();
        let mut continuation = Continuation::default();
        continuation.select(&train);
        continuation.begin(1);
        let mut output = TrainingOutput::default();
        output.synchronize(&train, model.workflow.training.as_ref(), None);
        assert!(!output.restore_history(&train, &continuation));
        assert!(output.saved().is_none());
        continuation.reply(1, inspect(&train.request.weightspath, 1, true));
        assert!(output.restore_history(&train, &continuation));
        assert_eq!(output.saved().unwrap().directory, "/configured/run-0002");
        assert!(output.saved().unwrap().continuation_selected);
        assert!(!output.restore_history(&train, &continuation));
        assert!(output.synchronize(&train, model.workflow.training.as_ref(), Some(6)));
        assert!(!output.restore_history(&train, &continuation));
        assert_eq!(output.saved().unwrap().directory, "/configured");
        assert!(!output.saved().unwrap().continuation_selected);
    }

    #[test]
    fn live_selection_discards_saved_correlations_and_stale_pages() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.workflow.output.select_saved("/saved".into());
        model.workflow.output.saved_mut().unwrap().load = HistoryLoad::Opening(2);
        model.workflow.output.live();
        model
            .project_training_reply(
                2,
                TrainingApplicationReply::OpenRun(crate::generated::TrainingOpenedRun {
                    checkpointpath: None,
                    deployment: None,
                    selected: None,
                    generation: 7,
                    directory: "/saved".into(),
                    run: None,
                }),
            )
            .unwrap();
        model
            .project_training_reply(
                3,
                TrainingApplicationReply::History(crate::generated::TrainingHistoryPage {
                    generation: 7,
                    nextcursor: 4096,
                    more: true,
                    records: vec![],
                }),
            )
            .unwrap();
        assert!(model.workflow.output.saved().is_none());
    }
}

impl ApplicationModel {
    /// Update compilation notices from the installed dataset outcome.
    pub(super) fn observe_dataset(&mut self) {
        if let Some(state) = &self.workflow.dataset {
            use crate::generated::ArtifactTerminalOutcome as Outcome;
            self.notices
                .terminal(Origin::Dataset, 0, state.generation, || {
                    match state.terminal.outcome {
                        Outcome::Failed => Some(failure(state.terminal.detail.clone())),
                        Outcome::Refused => Some(warning(
                            "Compilation refused",
                            state.terminal.detail.clone(),
                        )),
                        _ => None,
                    }
                });
        }
    }
    /// Reconcile training execution, provider, remote and model failure notices.
    pub(super) fn observe_training(&mut self) {
        let Some(state) = &self.workflow.training else {
            return;
        };
        self.notices
            .terminal(Origin::Provider, 0, state.offers.revision, || {
                (state.offers.outcome == crate::generated::ProviderQueryOutcome::Failed)
                    .then(|| failure(state.offers.detail.clone()))
            });
        self.notices
            .terminal(Origin::Remote, 0, state.remote.revision, || {
                matches!(
                    state.remote.outcome,
                    crate::generated::RemoteOperationOutcome::Failed
                        | crate::generated::RemoteOperationOutcome::Inconclusive
                )
                .then(|| failure(state.remote.detail.clone()))
            });
        let run = state
            .metrics
            .as_ref()
            .map_or("", |record| record.runid.as_str());
        self.notices
            .run_condition(Origin::History, run, state.persistence.degraded, || {
                warning(
                    "History incomplete",
                    format!(
                        "{} ({} records dropped)",
                        state.persistence.error, state.persistence.droppedrecords
                    ),
                )
            });
        // Bootstrap seeds/rebases native run ownership before retained metrics
        // ingest. The metrics owner publishes subsequent actual count changes.
        if self.notices.bootstrapping() {
            let dropped = state
                .metrics
                .as_ref()
                .map_or(0, |record| record.droppedbefore);
            self.notices
                .run_condition(Origin::HistoryDropped, run, dropped > 0, || {
                    warning(
                        "History incomplete",
                        format!("{dropped} training records were dropped."),
                    )
                });
        }
        // Only the current fatal record identifies the model cause of this
        // process terminal. Retained failures alone cannot suppress an unrelated
        // process error. Keep the complete process status/advice with that cause.
        let process_cause = state
            .metrics
            .as_ref()
            .filter(|record| {
                record.role == crate::generated::TrainingRecordRole::Terminal
                    && record.progress.phase == crate::generated::TrainingPhase::Error
                    && state.local.terminal.outcome
                        == crate::generated::ComputeOperationOutcome::Failed
                    && state.local.terminal.generation == state.local.generationfrontier
            })
            .and_then(|record| record.progress.failure.as_ref())
            .filter(|cause| {
                state.sources.failures.iter().any(|fact| {
                    fact.sessionid == cause.sessionid
                        && fact.modelid == cause.modelid
                        && fact.firstcause == cause.firstcause
                })
            });
        for fact in &state.sources.failures {
            let detail = process_cause
                .filter(|cause| {
                    fact.sessionid == cause.sessionid
                        && fact.modelid == cause.modelid
                        && fact.firstcause == cause.firstcause
                })
                .map(|_| state.local.terminal.detail.as_str());
            self.notices
                .training_failure(state.local.generationfrontier, fact, detail);
        }
        if process_cause.is_none() {
            observe_compute(&mut self.notices, FeatureId::Train, &state.local.terminal);
        } else {
            self.notices.terminal(
                Origin::Compute(FeatureId::Train),
                0,
                state.local.terminal.generation,
                || None,
            );
        }
        if let Some(execution) = &state.sources.execution {
            let facts = &execution.training;
            if facts.admittedcapacity > 0 {
                self.notices.terminal(Origin::TrainingLimitation, 0, facts.operationgeneration, || match facts.limitation {
                    crate::generated::ExecutionLimitation::ExperimentalIndependentModels => Some(warning("Experimental training policy", "Independent training uses separate model trajectories; RF-DETR model soups remain experimental.")),
                    crate::generated::ExecutionLimitation::ExperimentalPeriodicAveraging => Some(warning("Experimental training policy", "Periodic averaging retains per-model optimizer and EMA state; mixed optimizers are experimental.")),
                    _ => None,
                });
            }
            if facts.admittedcapacity > 0
                && state
                    .sources
                    .distributions
                    .iter()
                    .any(|facts| facts.missingclasses > 0)
            {
                self.notices.terminal(Origin::TrainingSupport, 0, facts.operationgeneration, ||
                    Some(warning("Sparse class support", "Some admitted training models have no unique images for one or more classes. Repeated draws increase exposure but cannot create missing support.")));
            }
            let validation = &execution.validation;
            if validation.admittedcapacity > 0 {
                self.notices.terminal(
                    Origin::TrainingValidationCapacity,
                    0,
                    validation.operationgeneration,
                    || {
                        matches!(
                            validation.limitation,
                            crate::generated::ExecutionLimitation::SourceCapacity
                                | crate::generated::ExecutionLimitation::BackendCapacity
                        )
                        .then(|| {
                            warning(
                                "Training validation capacity limited",
                                format!(
                                    "Validation admits {} of {} requested lanes.",
                                    validation.admittedcapacity, validation.configuredcapacity
                                ),
                            )
                        })
                    },
                );
            }
        }
    }
    /// Report the terminal inspection result for its checkpoint generation.
    pub(super) fn observe_checkpoint(
        &mut self,
        state: &crate::generated::TrainingCheckpointInspection,
    ) {
        use crate::generated::TrainingInspectionStatus;
        self.notices
            .terminal(Origin::Checkpoint, 0, state.generation, || {
                match state.status {
                    TrainingInspectionStatus::Failed => Some(failure(state.error.clone())),
                    TrainingInspectionStatus::Ready if state.checkpoint.is_none() => Some(
                        UiError::protocol("Checkpoint inspection returned no capability."),
                    ),
                    _ => None,
                }
            });
    }
    /// Refresh prediction execution, source and preview notices from installed state.
    pub(super) fn observe_predict(&mut self) {
        if let Some(state) = &self.predict_snapshot {
            self.notices.visual_condition(
                Origin::PredictionPreview,
                state.operation.generationfrontier,
                state.previewstatusrevision,
                None,
            );
            self.notices.condition(
                Origin::PredictionInspection,
                !state.inspection.error.is_empty(),
                || failure(state.inspection.error.clone()),
            );
            observe_compute(
                &mut self.notices,
                FeatureId::Predict,
                &state.operation.terminal,
            );
            observe_inference_capacity(&mut self.notices, FeatureId::Predict, &state.execution);
        }
    }
    /// Reconcile capture lifecycle, deferred telemetry, collection updates and displayed catalog
    /// ownership.
    fn install_live_snapshot(
        &mut self,
        value: crate::generated::LiveSnapshot,
    ) -> Result<Observation, UiError> {
        /// Prefer a held sample's catalog over the current capture catalog.
        fn displayed_catalog(
            state: &crate::generated::LiveSnapshot,
        ) -> &crate::generated::LiveCatalogFact {
            state.heldcatalog.as_ref().unwrap_or(&state.catalog)
        }
        let previous_catalog = self
            .live_snapshot
            .as_ref()
            .map(|state| displayed_catalog(state).revision);
        let previous_storage = self
            .live_snapshot
            .as_ref()
            .and_then(|s| s.capture.desktopstorage);
        let route_changed = self.live_snapshot.as_ref().is_none_or(|old| {
            old.running != value.running
                || old.capture.identity.session != value.capture.identity.session
                || old.capture.desktoptransport != value.capture.desktoptransport
                || old.capture.desktopstorage != value.capture.desktopstorage
                || old.capture.transportrefusal != value.capture.transportrefusal
        });
        let observation = merge_live_snapshot(&mut self.live_snapshot, value)?;
        if let Some(catalog) = self.live_snapshot.as_ref().map(displayed_catalog)
            && previous_catalog != Some(catalog.revision)
        {
            self.live_catalog_rows.clear();
            self.live_catalog_partial = None;
            self.live_catalog_requested = None;
            self.live_catalog_cursor =
                (catalog.rows != 0).then_some(crate::generated::LiveCatalogCursor {
                    revision: catalog.revision,
                    row: 0,
                    offset: 0,
                });
        }
        if let Some(telemetry) = self.waiting_live_telemetry.take() {
            self.install_live_telemetry(telemetry);
        }
        if let Some(collection) = self.waiting_live_collection.take() {
            let result = self.install_live_collection(collection);
            self.report_projection(result);
        }

        if observation != Observation::Stale {
            let state = self
                .live_snapshot
                .as_ref()
                .expect("installed Live snapshot");
            self.workflow.cancelling_live_crop &= state.croppending;
            if route_changed {
                use crate::generated::{DesktopTransport, ScreenStorage};
                let capture = &state.capture;
                let path = capture.desktop_transfer_label();
                if previous_storage == Some(ScreenStorage::DmaBuf)
                    && capture.desktopstorage == Some(ScreenStorage::SharedMemory)
                {
                    self.notices.clear_condition(Origin::LiveDesktop);
                }
                self.notices.owned_condition(
                    Origin::LiveDesktop,
                    capture.identity.session,
                    state.running
                        && capture.desktoptransport == Some(DesktopTransport::PipeWire)
                        && !capture.transportrefusal.is_empty()
                        && path.is_some(),
                    || {
                        warning(
                            "Desktop DMA fallback",
                            format!("{}\n{}", capture.transportrefusal, path.unwrap()),
                        )
                    },
                );
            }
            Self::observe_live_pacing(&mut self.notices, state);
            self.notices
                .terminal(Origin::Compute(FeatureId::Live), 0, state.revision, || None);
            self.notices.terminal(
                Origin::LivePreview,
                state.capture.identity.session,
                state.view.revision,
                || {
                    (!state.viewfailure.is_empty()).then(|| {
                        super::notices::warning(
                            "Live preview unavailable",
                            state.viewfailure.clone(),
                        )
                    })
                },
            );
            let detail = state
                .assistresult
                .as_ref()
                .map_or("", |result| result.detail.as_str());
            self.notices
                .condition(Origin::LiveAssist, !detail.is_empty(), || {
                    super::notices::warning("Live selection unavailable", detail)
                });
        }
        Ok(observation)
    }
}

/// Report a terminal compute outcome for the responsible feature and operation.
pub(super) fn observe_compute(
    notices: &mut super::notices::NoticeStore,
    feature: FeatureId,
    state: &crate::generated::ComputeTerminal,
) {
    use crate::generated::ComputeOperationOutcome as Outcome;
    if matches!(
        state.outcome,
        Outcome::Running | Outcome::CancellationRequested
    ) {
        notices.ongoing(Origin::Compute(feature), 0, state.generation);
        return;
    }
    notices.terminal(
        Origin::Compute(feature),
        0,
        state.generation,
        || match state.outcome {
            Outcome::Failed => Some(failure(state.detail.clone())),
            Outcome::Refused => Some(warning("Operation refused", state.detail.clone())),
            _ => None,
        },
    );
}

/// Update the workflow's inference capacity warning from admitted execution facts.
fn observe_inference_capacity(
    notices: &mut super::notices::NoticeStore,
    feature: FeatureId,
    facts: &crate::generated::ExecutionFacts,
) {
    use crate::generated::ExecutionLimitation;
    if facts.admittedcapacity == 0 {
        return;
    }
    notices.terminal(
        Origin::InferenceCapacity(feature),
        0,
        facts.operationgeneration,
        || {
            let reason = match facts.limitation {
                ExecutionLimitation::SourceCapacity => "The selected source",
                ExecutionLimitation::BackendCapacity => "The selected backend",
                _ => return None,
            };
            Some(warning(
                "Inference capacity limited",
                format!(
                    "{reason} admits {} of {} requested lanes.",
                    facts.admittedcapacity, facts.configuredcapacity
                ),
            ))
        },
    );
}

impl ApplicationModel {
    /// Merge computation state and update the corresponding workflow notices.
    fn install_compute_snapshot(
        &mut self,
        page: FeatureId,
        snapshot: crate::generated::ComputeUiState,
    ) -> Result<(), UiError> {
        let target = match page {
            FeatureId::Validate => self
                .workflow
                .validation
                .as_mut()
                .map(|state| &mut state.operation),
            FeatureId::Export => self.workflow.export.as_mut(),
            _ => None,
        };
        if let Some(target) = target
            && super::reduction::merge_compute_state(target, snapshot)? != Observation::Stale
        {
            observe_compute(&mut self.notices, page, &target.terminal);
        }
        Ok(())
    }
}
