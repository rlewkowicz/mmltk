use super::notices::{Origin, failure, warning};
use crate::generated::{
    ArtifactUiState, ComputeUiState, FeatureId, FileDialogFact, SettingsUiState, TrainingSnapshot,
};

#[derive(Debug, Clone)]
pub struct WorkflowModel {
    pub dataset: Option<ArtifactUiState>,
    pub training: Option<TrainingSnapshot>,
    pub train_continuation: Continuation,
    pub output: TrainingOutput,
    pub validation: Option<crate::generated::ValidationSnapshot>,
    pub validation_details: Option<crate::generated::EvaluationDetailPage>,
    pub export: Option<ComputeUiState>,
    settings_revision: Option<u64>,
    pub pending_start: Option<PendingStart>,
    pub(super) cancelling_live_crop: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ContinuationMode {
    Transfer,
    Resume,
}

#[derive(Debug, Clone, Default)]
pub enum CheckpointCapability {
    #[default]
    Idle,
    Pending {
        request: Option<u64>,
        generation: Option<u64>,
    },
    Ready(crate::generated::TrainingCheckpointCapability),
    Failed,
}

#[derive(Debug, Clone)]
pub struct Continuation {
    pub mode: ContinuationMode,
    pub selection: Option<crate::generated::ModelSelectionKey>,
    pub artifact: Option<String>,
    pub capability: CheckpointCapability,
    pub mode_chosen: bool,
    pub cancel_needed: bool,
    pub refresh_requested: bool,
    observed: Option<crate::generated::TrainingCheckpointInspection>,
}
impl Default for Continuation {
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
    pub fn matches(&self, train: &crate::generated::TrainViewState) -> bool {
        !self.refresh_requested && self.selection_matches(train)
    }
    pub(crate) fn selection_matches(&self, train: &crate::generated::TrainViewState) -> bool {
        self.selection.as_ref() == Some(&crate::generated::project_train_model_key(train))
            && self.artifact.as_deref() == Some(train.request.weightspath.as_str())
    }
    pub fn select(&mut self, train: &crate::generated::TrainViewState) {
        self.refresh_requested = false;
        self.cancel_needed |= matches!(self.capability, CheckpointCapability::Pending { .. });
        self.selection = Some(crate::generated::project_train_model_key(train));
        self.artifact = Some(train.request.weightspath.clone());
        self.capability = CheckpointCapability::Idle;
        self.mode = ContinuationMode::Transfer;
        self.mode_chosen = false;
        self.observed = None;
    }
    pub fn checkpoint(&self) -> Option<&crate::generated::TrainingCheckpointCapability> {
        if let CheckpointCapability::Ready(value) = &self.capability {
            Some(value)
        } else {
            None
        }
    }
    pub fn request(&self) -> Option<u64> {
        if let CheckpointCapability::Pending { request, .. } = self.capability {
            request
        } else {
            None
        }
    }
    pub fn begin(&mut self, request: u64) {
        self.cancel_needed = false;
        self.capability = CheckpointCapability::Pending {
            request: Some(request),
            generation: None,
        };
    }
    pub fn fail(&mut self, correlation: u64) -> bool {
        if self.request() != Some(correlation) {
            return false;
        }
        self.capability = CheckpointCapability::Failed;
        true
    }
    pub fn reply(
        &mut self,
        correlation: u64,
        value: crate::generated::TrainingCheckpointInspection,
    ) {
        if self.request() != Some(correlation) {
            return;
        }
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
                    if !self.mode_chosen {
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

// Inspection has its own generation and terminal frontier. Training progress may
// overtake its critical event without changing which checkpoint was inspected.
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

#[derive(Debug, Clone, Copy, Default)]
pub enum HistoryLoad {
    #[default]
    Idle,
    Opening(u64),
    Paging(u64),
    Failed,
}
#[derive(Debug, Clone)]
pub struct SavedTrainingOutput {
    pub directory: String,
    pub run: Option<crate::generated::TrainingOpenedRun>,
    pub page: Option<crate::generated::TrainingHistoryPage>,
    pub load: HistoryLoad,
    pub continuation_selected: bool,
}
#[derive(Debug, Clone, Default)]
pub enum TrainingOutputSource {
    #[default]
    Live,
    Saved(SavedTrainingOutput),
}
#[derive(Debug, Clone, Default)]
pub struct TrainingOutput {
    source: TrainingOutputSource,
    settings: Option<(bool, String)>,
    dialog_generation: u64,
}
impl TrainingOutput {
    pub fn saved(&self) -> Option<&SavedTrainingOutput> {
        if let TrainingOutputSource::Saved(value) = &self.source {
            Some(value)
        } else {
            None
        }
    }
    pub fn saved_mut(&mut self) -> Option<&mut SavedTrainingOutput> {
        if let TrainingOutputSource::Saved(value) = &mut self.source {
            Some(value)
        } else {
            None
        }
    }
    pub fn run(&self) -> Option<&crate::generated::TrainingOpenedRun> {
        self.saved().and_then(|saved| saved.run.as_ref())
    }
    pub fn page(&self) -> Option<&crate::generated::TrainingHistoryPage> {
        self.saved().and_then(|saved| saved.page.as_ref())
    }
    pub fn select_saved(&mut self, directory: String) {
        self.source = TrainingOutputSource::Saved(SavedTrainingOutput {
            directory,
            run: None,
            page: None,
            load: HistoryLoad::Idle,
            continuation_selected: false,
        });
    }
    pub fn live(&mut self) {
        self.source = TrainingOutputSource::Live;
    }
    pub fn start(
        &mut self,
        train: &crate::generated::TrainViewState,
        dialog_generation: Option<u64>,
    ) {
        self.settings = Some((train.output.automatic, train.output.directory.clone()));
        if let Some(generation) = dialog_generation {
            self.dialog_generation = generation;
        }
        self.live();
    }
    pub fn fail(&mut self, correlation: u64) -> bool {
        let Some(saved) = self.saved_mut() else {
            return false;
        };
        if matches!(saved.load, HistoryLoad::Opening(value) | HistoryLoad::Paging(value) if value == correlation)
        {
            saved.load = HistoryLoad::Failed;
            true
        } else {
            false
        }
    }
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
        if !changed && !explicit {
            return false;
        }
        let bootstrap = self.settings.is_none();
        self.settings = Some((train.output.automatic, train.output.directory.clone()));
        if let Some(generation) = browse {
            self.dialog_generation = generation;
        }
        let native_live = native.is_some_and(|snapshot| {
            snapshot.activity != crate::generated::TrainingActivity::Idle
                || !snapshot.local.output.directory.is_empty()
        });
        if !train.output.automatic
            && !train.output.directory.is_empty()
            && (explicit || !bootstrap || !native_live)
        {
            self.select_saved(train.output.directory.clone());
        } else {
            self.live();
        }
        true
    }
}

#[derive(Debug, Clone)]
pub enum StartInputs {
    Train(crate::generated::TrainViewState),
    Validate {
        settings: crate::generated::ValidateViewState,
        inherited_source: Option<(bool, String)>,
    },
    Predict(crate::generated::PredictViewState),
}

impl StartInputs {
    pub fn capture(
        settings: &crate::generated::GuiSettingsState,
        feature: FeatureId,
    ) -> Option<Self> {
        match feature {
            FeatureId::Train => Some(Self::Train(settings.workflows.train.clone())),
            FeatureId::Validate => Some(Self::Validate {
                settings: settings.workflows.validate.clone(),
                inherited_source: validation_inherited_source(settings)
                    .map(|(inferred, path)| (inferred, path.to_owned())),
            }),
            FeatureId::Predict => Some(Self::Predict(settings.workflows.predict.clone())),
            _ => None,
        }
    }

    pub fn matches(&self, settings: &crate::generated::GuiSettingsState) -> bool {
        match self {
            Self::Train(value) => value == &settings.workflows.train,
            Self::Validate {
                settings: value,
                inherited_source,
            } => {
                let mut current = settings.workflows.validate.clone();
                current.display = value.display.clone();
                value == &current
                    && inherited_source
                        .as_ref()
                        .map(|(inferred, path)| (*inferred, path.as_str()))
                        == validation_inherited_source(settings)
            }
            Self::Predict(value) => value == &settings.workflows.predict,
        }
    }
}

// Track the configured source rather than the normalized request path: native
// settlement may materialize inferred paths without changing the user's intent.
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

#[derive(Debug, Clone)]
pub struct PendingStart {
    pub validation_preview: crate::generated::ValidationRunPreview,
    pub prediction_preview: crate::generated::PredictionRunPreview,
    pub prediction_saving: crate::generated::PredictionOutputSettings,
    pub prediction_population: u64,
    pub feature: FeatureId,
    pub inputs: StartInputs,
    pub preparation: StartPreparation,
    pub resume_checkpoint: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StartPreparation {
    Waiting,
    ResumeQueued,
    Restoring { correlation: u64, cancelled: bool },
    Restored,
    Selecting { correlation: u64, cancelled: bool },
    Active { generation: u64, cancelled: bool },
    Stopping { generation: u64, correlation: u64 },
}

impl StartPreparation {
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

#[derive(Debug, Clone, PartialEq)]
pub struct ModelSelectionReceipt {
    pub workflow: FeatureId,
    pub settings_revision: u64,
    pub selection: crate::generated::ModelSettingsProjection,
}

impl Default for WorkflowModel {
    fn default() -> Self {
        Self {
            dataset: None,
            training: None,
            train_continuation: Default::default(),
            output: Default::default(),
            validation: None,
            validation_details: None,
            export: None,
            settings_revision: None,
            pending_start: None,
            cancelling_live_crop: false,
        }
    }
}

impl WorkflowModel {
    pub fn cancel_start(&mut self) {
        let Some(pending) = self.pending_start.as_mut() else {
            return;
        };
        match &mut pending.preparation {
            StartPreparation::Waiting
            | StartPreparation::ResumeQueued
            | StartPreparation::Restored => self.pending_start = None,
            StartPreparation::Restoring { cancelled, .. } => *cancelled = true,
            StartPreparation::Selecting { cancelled, .. }
            | StartPreparation::Active { cancelled, .. } => *cancelled = true,
            StartPreparation::Stopping { .. } => {}
        }
    }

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
                cancelled,
            } if correlation == owned => match reply {
                Ok(crate::generated::ApplicationReply::TrainingPrepareResume(checkpoint))
                    if !cancelled =>
                {
                    pending.resume_checkpoint = Some(checkpoint.path.clone());
                    pending.preparation = StartPreparation::Restored;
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

    pub fn install_settings(&mut self, snapshot: &SettingsUiState) {
        self.settings_revision = Some(snapshot.revision);
    }

    pub fn model_selection_receipt(
        &self,
        workflow: FeatureId,
        settings: &crate::generated::GuiSettingsState,
    ) -> Option<ModelSelectionReceipt> {
        Some(ModelSelectionReceipt {
            workflow,
            settings_revision: self.settings_revision?,
            selection: crate::generated::project_model_settings(settings, workflow)?,
        })
    }

    pub fn dialogs(&self, feature: FeatureId) -> impl Iterator<Item = &'static FileDialogFact> {
        crate::generated::FILE_DIALOGS
            .iter()
            .filter(move |fact| fact.workflows.contains(&feature))
    }
}

use super::{
    ApplicationEvent, ApplicationModel, ApplicationReply, Observation, PresentationSourceKind,
    UiError, merge_compute_snapshot, merge_live_snapshot,
};

impl crate::generated::DatasetApplicationProjection<UiError> for ApplicationModel {
    fn project_dataset_snapshot(
        &mut self,
        value: crate::generated::ArtifactUiState,
    ) -> Result<(), UiError> {
        self.install_dataset_snapshot(value).map(|_| ())
    }

    fn project_dataset_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::DatasetDatasetProgress(value) => {
                if let Err(error) = self.install_dataset_progress(value.snapshot) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                } else {
                    self.observe_dataset();
                }
            }
            ApplicationEvent::DatasetDatasetChanged(value) => {
                if let Err(error) = self.install_dataset_snapshot(value.snapshot) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
            }

            _ => unreachable!("generated Dataset dispatch supplied another system event"),
        }
    }

    fn project_dataset_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::DatasetCompile(snapshot)
            | ApplicationReply::DatasetStop(snapshot) => snapshot,
            _ => unreachable!("generated Dataset dispatch supplied another system reply"),
        };
        if let Err(error) = self.install_dataset_snapshot(snapshot) {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
}

impl crate::generated::TrainingApplicationProjection<UiError> for ApplicationModel {
    fn project_training_snapshot(
        &mut self,
        value: crate::generated::TrainingSnapshot,
    ) -> Result<(), UiError> {
        self.install_training_snapshot(value).map(|_| ())
    }

    fn project_training_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::TrainingTrainingProgress(value) => {
                if let Err(error) = self.install_training_progress(value) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
            }
            ApplicationEvent::TrainingTrainingChanged(value) => {
                self.install_training_reply_snapshot(value.snapshot);
            }
            ApplicationEvent::TrainingTrainingInspectionChanged(value) => {
                if let Err(error) = self.install_checkpoint_inspection(value.inspection) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
            }
            _ => unreachable!("generated Training dispatch supplied another system event"),
        }
    }

    fn project_training_reply(&mut self, correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::TrainingOpenRun(value) => {
                if let Some(saved) = self.workflow.output.saved_mut()
                    && matches!(saved.load, HistoryLoad::Opening(owned) if owned == correlation)
                {
                    saved.load = HistoryLoad::Idle;
                    saved.run = Some(value);
                    saved.page = None;
                }
                return;
            }
            ApplicationReply::TrainingHistory(value) => {
                if let Some(saved) = self.workflow.output.saved_mut()
                    && matches!(saved.load, HistoryLoad::Paging(owned) if owned == correlation)
                    && saved
                        .run
                        .as_ref()
                        .is_some_and(|run| run.generation == value.generation)
                {
                    saved.load = HistoryLoad::Idle;
                    saved.page = Some(value);
                }
                return;
            }
            ApplicationReply::TrainingInspectCheckpoint(value) => {
                if let Err(error) = self.install_checkpoint_inspection(value.clone()) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
                self.workflow.train_continuation.reply(correlation, value);
                return;
            }
            ApplicationReply::TrainingCancelCheckpointInspection(value) => {
                if let Err(error) = self.install_checkpoint_inspection(value) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
                return;
            }
            ApplicationReply::TrainingPrepareResume(_) => return,
            ApplicationReply::TrainingResume(snapshot)
            | ApplicationReply::TrainingStart(snapshot)
            | ApplicationReply::TrainingStop(snapshot)
            | ApplicationReply::TrainingQuery(snapshot)
            | ApplicationReply::TrainingSelect(snapshot)
            | ApplicationReply::TrainingClear(snapshot)
            | ApplicationReply::TrainingStartRemote(snapshot)
            | ApplicationReply::TrainingStopRemote(snapshot)
            | ApplicationReply::TrainingRetryReconciliation(snapshot) => snapshot,
            _ => unreachable!("generated Training dispatch supplied another system reply"),
        };
        self.install_training_reply_snapshot(snapshot);
    }
}

impl ApplicationModel {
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

    fn install_training_reply_snapshot(&mut self, snapshot: crate::generated::TrainingSnapshot) {
        match self.install_training_snapshot(snapshot) {
            Err(error) => self.report_error(crate::view_model::notices::Origin::Protocol, error),
            Ok(_) => {}
        }
    }
}

impl ApplicationModel {
    fn install_validation_snapshot(
        &mut self,
        mut value: crate::generated::ValidationSnapshot,
    ) -> Result<(), UiError> {
        let mut installed = true;
        if let Some(current) = self.workflow.validation.as_ref() {
            if value.sampleselectionrevision == current.sampleselectionrevision {
                let mut sample = value.clone();
                sample.operation = current.operation.clone();
                sample.execution = current.execution.clone();
                sample.metrics = current.metrics.clone();
                sample.deployment = current.deployment.clone();
                sample.detailrows = current.detailrows;
                sample.overlayselection = current.overlayselection.clone();
                if sample != *current {
                    return Err(UiError::protocol(
                        "inconsistent Validation sample selection revision",
                    ));
                }
            }
            if value.overlayselection.revision == current.overlayselection.revision
                && value.overlayselection != current.overlayselection
            {
                return Err(UiError::protocol(
                    "inconsistent Validation overlay selection revision",
                ));
            }
            let selection = if value.overlayselection.revision < current.overlayselection.revision {
                current.overlayselection.clone()
            } else {
                value.overlayselection.clone()
            };
            let mut operation = current.operation.clone();
            let outcome =
                super::reduction::merge_compute_state(&mut operation, value.operation.clone())?;
            installed = outcome != Observation::Stale;
            let execution = super::reduction::merge_execution_facts(
                &current.execution,
                value.execution.clone(),
            )?;
            if outcome == Observation::Stale {
                value.metrics = current.metrics.clone();
                value.deployment = current.deployment.clone();
                value.detailrows = current.detailrows;
            }
            if value.sampleselectionrevision < current.sampleselectionrevision {
                let metrics = value.metrics.take();
                let deployment = value.deployment.take();
                let detail_rows = value.detailrows;
                value = current.clone();
                value.metrics = metrics;
                value.deployment = deployment;
                value.detailrows = detail_rows;
            }
            value.operation = operation;
            value.execution = execution;
            value.overlayselection = selection;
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
            .is_some_and(|image| image.overlays != value.overlays)
        {
            // A completed overlay edit can race an older Upscale reply and
            // publication. Restore the native source so its replacement can
            // draw, retaining the requested method for that exact new input.
            self.set_foreground_visual(Some(PresentationSourceKind::Validation));
        }
        self.workflow.validation = Some(value);
        Ok(())
    }
}
impl crate::generated::ValidationApplicationProjection<UiError> for ApplicationModel {
    fn project_validation_snapshot(
        &mut self,
        value: crate::generated::ValidationSnapshot,
    ) -> Result<(), UiError> {
        self.install_validation_snapshot(value)
    }
    fn project_validation_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::ValidationValidationProgress(value) => {
                self.install_compute_snapshot(FeatureId::Validate, value.operation)
            }
            ApplicationEvent::ValidationValidationChanged(value) => {
                if let Err(error) = self.install_validation_snapshot(value.snapshot) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
            }
            _ => unreachable!("generated Validation dispatch supplied another system event"),
        }
    }
    fn project_validation_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::ValidationStart(snapshot)
            | ApplicationReply::ValidationStop(snapshot)
            | ApplicationReply::ValidationSelectSample(snapshot)
            | ApplicationReply::ValidationCloseDetail(snapshot)
            | ApplicationReply::ValidationSetOverlays(snapshot) => snapshot,
            ApplicationReply::ValidationDetails(page) => {
                if self.workflow.validation.as_ref().is_some_and(|snapshot| {
                    snapshot.operation.generationfrontier == page.generation
                }) {
                    self.workflow.validation_details = Some(page);
                }
                return;
            }
            _ => unreachable!("generated Validation dispatch supplied another system reply"),
        };
        if let Err(error) = self.install_validation_snapshot(snapshot) {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
}

impl crate::generated::ExportSystemApplicationProjection<UiError> for ApplicationModel {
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

    fn project_exportsystem_event(&mut self, event: ApplicationEvent) {
        let snapshot = match event {
            ApplicationEvent::ExportSystemComputeProgressEvent(value) => value.snapshot,
            ApplicationEvent::ExportSystemComputeChanged(value) => value.snapshot,
            _ => unreachable!("generated Export dispatch supplied another system event"),
        };
        self.install_compute_snapshot(FeatureId::Export, snapshot);
    }

    fn project_exportsystem_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::ExportSystemStart(snapshot)
            | ApplicationReply::ExportSystemStop(snapshot) => snapshot,
            _ => unreachable!("generated Export dispatch supplied another system reply"),
        };
        self.install_compute_snapshot(FeatureId::Export, snapshot);
    }
}

impl crate::generated::PredictApplicationProjection<UiError> for ApplicationModel {
    fn project_predict_snapshot(
        &mut self,
        value: crate::generated::PredictSnapshot,
    ) -> Result<(), UiError> {
        self.install_predict_snapshot(value).map(|_| ())
    }

    fn project_predict_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::PredictPredictProgress(value) => {
                if let Err(error) = super::reduction::merge_predict_progress(
                    &mut self.predict_snapshot,
                    value.snapshot,
                ) {
                    self.report_error(crate::view_model::notices::Origin::Protocol, error);
                }
            }
            ApplicationEvent::PredictPredictChanged(value) => {
                match self.install_predict_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(_) => {}
                }
            }
            ApplicationEvent::PredictPredictFailed(value) => {
                match self.install_predict_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed | Observation::Current) => {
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
                    Ok(Observation::Stale) => {}
                }
            }
            _ => unreachable!("generated Predict dispatch supplied another system event"),
        }
    }

    fn project_predict_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::PredictInspect(snapshot)
            | ApplicationReply::PredictStart(snapshot)
            | ApplicationReply::PredictStop(snapshot)
            | ApplicationReply::PredictPause(snapshot) => snapshot,
            _ => unreachable!("generated Predict dispatch supplied another system reply"),
        };
        if let Err(error) = self.install_predict_snapshot(snapshot) {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
}

impl ApplicationModel {
    fn install_live_collection(&mut self, collection: crate::generated::LiveCollectionState) {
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
        if let Err(error) = outcome {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
    fn install_live_telemetry(&mut self, frame: crate::generated::LiveTelemetry) {
        if let Some(state) = self.live_snapshot.as_mut() {
            if frame.lifecyclerevision <= state.lifecyclerevision {
                if frame.lifecyclerevision == state.lifecyclerevision
                    && frame.revision > state.revision
                {
                    frame.apply_to(state);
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
    pub(crate) fn has_live_catalog_row(
        &self,
        cursor: &crate::generated::LiveCatalogCursor,
    ) -> bool {
        self.live_catalog_rows
            .get(cursor.row as usize)
            .is_some_and(|row| row.cursor == *cursor)
    }

    pub(crate) fn next_live_catalog_page(&self) -> Option<crate::generated::LiveCatalogCursor> {
        if self.pending.len() >= super::MAX_PENDING_INTENTS
            || self.live_catalog_requested == self.live_catalog_cursor
        {
            return None;
        }
        self.live_catalog_cursor.clone()
    }
    pub(crate) fn live_catalog_page_submitted(
        &mut self,
        cursor: crate::generated::LiveCatalogCursor,
    ) {
        self.live_catalog_requested = Some(cursor);
    }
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
    fn project_live_snapshot(
        &mut self,
        value: crate::generated::LiveSnapshot,
    ) -> Result<(), UiError> {
        self.install_live_snapshot(value).map(|_| ())
    }

    fn project_live_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::LiveLiveCollectionChanged(event) => {
                self.install_live_collection(event.collection)
            }
            ApplicationEvent::LiveLiveTelemetry(frame) => {
                self.install_live_telemetry(frame);
            }
            ApplicationEvent::LiveLiveChanged(crate::generated::LiveChanged { snapshot }) => {
                match self.install_live_snapshot(snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed) => {
                        if self.presentation_model.foreground()
                            == Some(PresentationSourceKind::Live)
                        {
                            self.set_foreground_visual(Some(PresentationSourceKind::Live));
                        }
                    }
                    Ok(Observation::Current | Observation::Stale) => {}
                }
            }
            ApplicationEvent::LiveLiveVideoDevicesChanged(value) => {
                self.install_video_devices(value)
            }
            ApplicationEvent::LiveLiveFailed(value) => {
                let generation = value.snapshot.revision;
                match self.install_live_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Installed | Observation::Current) => {
                        self.notices.terminal(
                            super::notices::Origin::Compute(FeatureId::Live),
                            0,
                            generation,
                            || Some(super::notices::failure(value.detail)),
                        );
                    }
                    Ok(Observation::Stale) => {}
                }
            }
            _ => unreachable!("generated Live dispatch supplied another system event"),
        }
    }

    fn project_live_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let cancelling = matches!(&reply, ApplicationReply::LiveCancelCropEdit(_));
        let snapshot = match reply {
            ApplicationReply::LiveRefreshVideoDevices(value) => {
                return self.install_video_devices(value);
            }
            ApplicationReply::LiveReadCatalog(page) => {
                self.install_live_catalog_page(page);
                return;
            }
            ApplicationReply::LiveAssistClick(snapshot)
            | ApplicationReply::LivePreviewAssist(snapshot)
            | ApplicationReply::LiveStartCollection(snapshot)
            | ApplicationReply::LiveStopCollection(snapshot)
            | ApplicationReply::LiveKeep(snapshot)
            | ApplicationReply::LiveHold(snapshot)
            | ApplicationReply::LiveResume(snapshot)
            | ApplicationReply::LiveStart(snapshot)
            | ApplicationReply::LiveStop(snapshot)
            | ApplicationReply::LiveEditPolicy(snapshot)
            | ApplicationReply::LiveBeginCropEdit(snapshot)
            | ApplicationReply::LiveApplyCrop(snapshot)
            | ApplicationReply::LiveUndoCrop(snapshot)
            | ApplicationReply::LiveCancelCropEdit(snapshot) => snapshot,
            _ => unreachable!("generated Live dispatch supplied another system reply"),
        };
        match self.install_live_snapshot(snapshot) {
            Err(error) => self.report_error(crate::view_model::notices::Origin::Protocol, error),
            Ok(_) if cancelling => {
                // The event confirming withdrawal can arrive before this reply.
                self.workflow.cancelling_live_crop = self
                    .live_snapshot
                    .as_ref()
                    .is_some_and(|state| state.croppending);
            }
            Ok(_) => {}
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn live_policy_acknowledges_the_preview_without_replacing_persisted_preferences() {
        use crate::generated::LiveApplicationProjection;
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
        model.project_live_reply(1, ApplicationReply::LiveEditPolicy(preview.clone()));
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
        model.project_live_event(ApplicationEvent::LiveLiveCollectionChanged(
            LiveCollectionChanged {
                collection: progress.clone(),
            },
        ));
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
        let inherited = StartInputs::capture(&settings, FeatureId::Validate).unwrap();
        settings.workflows.train.request.valcompiledpath = "/normalized/val.bin".into();
        assert!(inherited.matches(&settings));
        settings.workflows.train.compileddatasetdir = "/new-source".into();
        assert!(!inherited.matches(&settings));
        settings.workflows.train.usecompileddirectorydefaults = false;
        let manual = StartInputs::capture(&settings, FeatureId::Validate).unwrap();
        settings.workflows.train.request.valcompiledpath = "/another.bin".into();
        assert!(!manual.matches(&settings));
        settings.workflows.validate.request.compiledpath = "/independent.bin".into();
        let explicit = StartInputs::capture(&settings, FeatureId::Validate).unwrap();
        settings.workflows.train.usecompileddirectorydefaults = true;
        settings.workflows.train.compileddatasetdir = "/unrelated".into();
        assert!(explicit.matches(&settings));
        settings.workflows.validate.request.compiledpath.clear();
        assert!(!explicit.matches(&settings));
    }

    #[test]
    fn generated_catalog_and_dialog_facts_drive_workflow_availability() {
        assert!(!crate::generated::RFDETR_PRESET_CATALOG.is_empty());
        let mut model = WorkflowModel::default();
        assert!(
            model
                .dialogs(crate::generated::FeatureId::Train)
                .any(|dialog| dialog.stable_field_id != 0)
        );
        assert_eq!(
            crate::generated::FEATURE_ID_VALUES.len(),
            crate::view::navigation::ORDER.len()
        );

        let settings = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
                _ => None,
            })
            .unwrap();
        model.install_settings(&settings);
        assert_eq!(model.settings_revision, Some(settings.revision));
    }

    #[test]
    fn model_selection_receipt_names_the_workflow_and_current_settings_revision() {
        let mut model = WorkflowModel::default();
        let settings = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
                _ => None,
            })
            .unwrap();
        model.install_settings(&settings);
        let receipt = model
            .model_selection_receipt(FeatureId::Predict, &settings.settingsstate)
            .unwrap();
        assert_eq!(receipt.workflow, FeatureId::Predict);
        assert_eq!(receipt.settings_revision, settings.revision);
    }
}

#[cfg(test)]
mod validation_tests {
    use super::*;
    use crate::generated::{
        ApplicationIntentEndpoint, ValidationApplicationProjection, ValidationChanged,
        ValidationProgress,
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
        model.project_validation_event(ApplicationEvent::ValidationValidationChanged(
            ValidationChanged {
                snapshot: current.clone(),
            },
        ));
        let mut old = current.clone();
        old.operation.generationfrontier = 1;
        old.sampleselectionrevision = 8;
        model.project_validation_event(ApplicationEvent::ValidationValidationChanged(
            ValidationChanged { snapshot: old },
        ));
        let installed = model.workflow.validation.as_ref().unwrap();
        assert_eq!(installed.operation.generationfrontier, 2);
        assert_eq!(installed.sampleselectionrevision, 8);
        let mut progress = current.operation.clone();
        progress.progress.sequence = 2;
        model.project_validation_event(ApplicationEvent::ValidationValidationProgress(
            ValidationProgress {
                operation: progress,
            },
        ));
        assert_eq!(
            model.workflow.validation.as_ref().unwrap().contentidentity,
            11
        );
        model.project_validation_reply(
            1,
            ApplicationReply::ValidationDetails(crate::generated::EvaluationDetailPage {
                generation: 1,
                total: 0,
                offset: 0,
                rows: vec![],
            }),
        );
        assert!(model.workflow.validation_details.is_none());
        model.project_validation_reply(
            2,
            ApplicationReply::ValidationDetails(crate::generated::EvaluationDetailPage {
                generation: 2,
                total: 0,
                offset: 0,
                rows: vec![],
            }),
        );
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
        model.project_validation_reply(
            11,
            ApplicationReply::ValidationSetOverlays(snapshot.clone()),
        );
        let selected = model.workflow.validation.as_ref().unwrap();
        assert_eq!(selected.overlays, applied);
        assert!(!selected.overlayselection.value.groundtruthlayer);
        // A late reply for an older selection cannot undo a superseding target.
        let older = snapshot.clone();
        snapshot.overlayselection.revision += 1;
        snapshot.overlayselection.value.predictionlayer = false;
        model.install_validation_snapshot(snapshot.clone()).unwrap();
        model.project_validation_reply(11, ApplicationReply::ValidationSetOverlays(older));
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
        older.overlays.predictionboxes = !older.overlays.predictionboxes;
        older.operation.progress.sequence = 2;
        older.deployment.as_mut().unwrap().precision =
            crate::generated::DeploymentPrecision::Float32;
        let deployment = older.deployment.clone();
        model.install_validation_snapshot(older).unwrap();
        let installed = model.workflow.validation.as_ref().unwrap();
        assert_eq!(
            installed.sampleselectionrevision,
            baseline.sampleselectionrevision
        );
        assert_eq!(installed.contentidentity, baseline.contentidentity);
        assert_eq!(installed.overlays, baseline.overlays);
        assert_eq!(installed.operation.progress.sequence, 2);
        assert_eq!(installed.deployment, deployment);
        let mut newer = baseline.clone();
        newer.sampleselectionrevision += 1;
        newer.operation.generationfrontier -= 1;
        newer.overlays.predictionboxes = !newer.overlays.predictionboxes;
        model.install_validation_snapshot(newer.clone()).unwrap();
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
                    model.project_training_event(
                        ApplicationEvent::TrainingTrainingInspectionChanged(
                            crate::generated::TrainingInspectionChanged {
                                inspection: ready.clone(),
                            },
                        ),
                    );
                }
                assert!(model.workflow.train_continuation.checkpoint().is_none());
                model.project_training_reply(
                    1,
                    ApplicationReply::TrainingInspectCheckpoint(running),
                );
                if !event_first {
                    assert!(model.workflow.train_continuation.checkpoint().is_none());
                    model.project_training_event(
                        ApplicationEvent::TrainingTrainingInspectionChanged(
                            crate::generated::TrainingInspectionChanged {
                                inspection: ready.clone(),
                            },
                        ),
                    );
                }
                assert_eq!(
                    model.workflow.train_continuation.checkpoint(),
                    ready.checkpoint.as_ref()
                );
                assert_eq!(
                    model.workflow.train_continuation.mode,
                    if resumable {
                        ContinuationMode::Resume
                    } else {
                        ContinuationMode::Transfer
                    }
                );
                model.project_training_reply(
                    2,
                    ApplicationReply::TrainingPrepareResume(ready.checkpoint.clone().unwrap()),
                );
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
        model.project_training_event(ApplicationEvent::TrainingTrainingInspectionChanged(
            crate::generated::TrainingInspectionChanged {
                inspection: ready.clone(),
            },
        ));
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
    }

    #[test]
    fn live_selection_discards_saved_correlations_and_stale_pages() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.workflow.output.select_saved("/saved".into());
        model.workflow.output.saved_mut().unwrap().load = HistoryLoad::Opening(2);
        model.workflow.output.live();
        model.project_training_reply(
            2,
            ApplicationReply::TrainingOpenRun(crate::generated::TrainingOpenedRun {
                checkpointpath: None,
                deployment: None,
                selected: None,
                generation: 7,
                directory: "/saved".into(),
                run: None,
            }),
        );
        model.project_training_reply(
            3,
            ApplicationReply::TrainingHistory(crate::generated::TrainingHistoryPage {
                generation: 7,
                nextcursor: 4096,
                more: true,
                records: vec![],
            }),
        );
        assert!(model.workflow.output.saved().is_none());
    }
}

impl ApplicationModel {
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
    fn install_live_snapshot(
        &mut self,
        value: crate::generated::LiveSnapshot,
    ) -> Result<Observation, UiError> {
        fn displayed_catalog(
            state: &crate::generated::LiveSnapshot,
        ) -> &crate::generated::LiveCatalogFact {
            state.heldcatalog.as_ref().unwrap_or(&state.catalog)
        }
        let previous_catalog = self
            .live_snapshot
            .as_ref()
            .map(|state| displayed_catalog(state).revision);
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
            self.install_live_collection(collection);
        }

        if observation != Observation::Stale {
            let state = self
                .live_snapshot
                .as_ref()
                .expect("installed Live snapshot");
            self.workflow.cancelling_live_crop &= state.croppending;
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
    pub(super) fn install_compute_snapshot(
        &mut self,
        page: FeatureId,
        snapshot: crate::generated::ComputeUiState,
    ) {
        let target = match page {
            FeatureId::Train => self
                .workflow
                .training
                .as_mut()
                .map(|state| &mut state.local),
            FeatureId::Validate => self
                .workflow
                .validation
                .as_mut()
                .map(|state| &mut state.operation),
            FeatureId::Export => self.workflow.export.as_mut(),
            FeatureId::Predict | FeatureId::Live | FeatureId::Annotate | FeatureId::Explore => None,
        };
        let Some(target) = target else {
            return;
        };
        match super::reduction::merge_compute_state(target, snapshot) {
            Err(error) => self.report_error(Origin::Protocol, error),
            Ok(Observation::Installed | Observation::Current) => {
                observe_compute(&mut self.notices, page, &target.terminal)
            }
            Ok(Observation::Stale) => {}
        }
    }
}
