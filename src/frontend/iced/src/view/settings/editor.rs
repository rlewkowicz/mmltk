use crate::generated::{
    ExecutionSettingsMask, FeatureId, GuiSettingsState, LiveSlotTarget, SettingsChange,
    SettingsFieldValue, SettingsUiState, SettingsUpdateRequest, TRAIN_EXECUTION_SLOT,
    settings_access::{FieldEdit, field_workflows::field_train::field_request::field_lanes},
};
use crate::view::shared::debounce::TrailingDebounce;

/// Wait 450 milliseconds after ordinary delayed settings edits before requesting persistence.
const PERSIST_DEBOUNCE_MS: u32 = 450;

/// Chooses when an accepted change should be submitted.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EditCadence {
    /// Wait for input to settle after the most recent change.
    Debounced,
    /// Cancel any pending delay and request submission now.
    Immediate,
}

/// Tells the application how to schedule accepted draft changes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EditSchedule {
    /// Wait for the current trailing timer to expire.
    Debounce(
        /// Generation to match against the expiration message.
        u64,
    ),
    /// Try to dispatch eligible changes without waiting for the timer.
    FlushNow,
}

/// Represents a candidate field change before atomic queue admission.
enum GroupEdit {
    /// Use a change produced by a generated settings setter.
    Generated(
        /// Typed update already applied to the candidate draft.
        SettingsChange,
    ),
    /// Resolve a stable field identity against the candidate settings.
    Identity(
        /// Nonzero field ID that must be unique within the group.
        u64,
        /// Value to convert and apply using the identified field.
        SettingsFieldValue,
    ),
}

/// Identifies the training and validation data behind worker text edits.
#[derive(Debug, Clone, PartialEq)]
enum WorkerSplits {
    /// Derive both splits from one compiled directory.
    Inferred(
        /// Selected compiled dataset directory used for inference of split paths.
        String,
    ),
    /// Keep independently selected training and validation datasets.
    Explicit {
        /// Explicit compiled training path.
        train: String,
        /// Explicit compiled validation path.
        validation: String,
    },
}

/// Captures the input choices against which unsaved worker values remain meaningful.
#[derive(Debug, Clone, PartialEq)]
struct WorkerSelection {
    /// Model selection mode of the training draft.
    source: crate::generated::ModelSelectionSource,
    /// Directory or explicit split choices captured when editing began.
    splits: WorkerSplits,
    /// Independent test path, preset, weights, resume and output selections.
    paths: [String; 5],
    /// Training GPU IDs in their configured order.
    devices: Vec<i32>,
    /// Additional worker device IDs selected for training.
    workers: Vec<i32>,
}
impl WorkerSelection {
    /// Snapshot worker dependencies including the separately selected test split in either
    /// directory mode.
    fn capture(settings: &GuiSettingsState) -> Self {
        let train = &settings.workflows.train;
        let request = &train.request;
        Self {
            source: train.modelsource,
            splits: if train.usecompileddirectorydefaults {
                WorkerSplits::Inferred(train.compileddatasetdir.clone())
            } else {
                WorkerSplits::Explicit {
                    train: request.traincompiledpath.clone(),
                    validation: request.valcompiledpath.clone(),
                }
            },
            // The optional test remains independently selected in both modes.
            paths: [
                request.testcompiledpath.clone(),
                request.presetname.clone(),
                request.weightspath.clone(),
                request.resumepath.clone(),
                request.outputdir.clone(),
            ],
            devices: request.deviceids.clone(),
            workers: request.workerdevices.clone(),
        }
    }
}

/// Maintains the settings draft, bounded edit queue and submission state.
#[derive(Debug, Clone)]
pub struct SettingsModel {
    /// Whether the preferences panel has been opened.
    pub open: bool,
    /// Whether to display the prompt for restoring defaults.
    pub reset_confirmation: bool,
    /// Editable settings copy, absent before installation or without authoritative state.
    pub draft: Option<GuiSettingsState>,
    /// Last installed Live slot and membership version.
    live_target: Option<LiveSlotTarget>,
    /// Generation used to reject field edits from an obsolete binding.
    scope: u64,
    /// Workflow currently authorized to deliver bound field edits.
    active_editor: Option<FeatureId>,
    /// Unsent field changes coalesced by stable ID in original queue order.
    queued: Vec<SettingsChange>,
    /// Pending replacement of the training lane configuration.
    queued_lanes: Option<crate::generated::TrainLaneConfiguration>,
    /// Pending request for a native training model count.
    queued_model_count: Option<u32>,
    /// Whether a dispatched transaction may change model membership.
    model_count_in_flight: bool,
    /// Whether a submitted workspace choice still awaits acknowledgement.
    route_in_flight: bool,
    /// Selected model ID for recipe edits, absent for the shared recipe.
    pub recipe_model: Option<u64>,
    /// Uncommitted per-worker batch counts as typed.
    pub worker_counts: Option<String>,
    /// Uncommitted per-worker caps as typed.
    pub worker_caps: Option<String>,
    /// Training selection for which pending worker text was entered.
    worker_selection: Option<WorkerSelection>,
    /// Whether the pending worker fields have been submitted since the last text edit.
    worker_submitted: bool,
    /// Per-execution-slot locks checked when admitting changes.
    pub execution_edit_locked: ExecutionSettingsMask,
    /// Trailing timer used to coalesce delayed persistence.
    pub(crate) debounce: TrailingDebounce,
    /// Whether one settings request is awaiting its result.
    update_in_flight: bool,
    /// Whether queued work remained after constructing the last submission.
    flush_deferred: bool,
    /// Whether an unsuccessful save or reset should be reported.
    pub(super) save_failed: bool,
}

impl Default for SettingsModel {
    /// Start without a draft or pending update and reserve the field edit queue.
    fn default() -> Self {
        Self {
            open: false,
            reset_confirmation: false,
            draft: None,
            live_target: None,
            scope: 0,
            active_editor: None,
            queued: Vec::with_capacity(crate::generated::SETTINGS_EDIT_CAPACITY),
            queued_lanes: None,
            queued_model_count: None,
            model_count_in_flight: false,
            route_in_flight: false,
            recipe_model: None,
            worker_counts: None,
            worker_caps: None,
            worker_selection: None,
            worker_submitted: false,
            execution_edit_locked: ExecutionSettingsMask::default(),
            debounce: TrailingDebounce::default(),
            update_in_flight: false,
            flush_deferred: false,
            save_failed: false,
        }
    }
}

impl SettingsModel {
    /// Return the generation to attach to new bound field edits.
    pub fn scope(&self) -> u64 {
        self.scope
    }

    /// Invalidate previously bound edits by advancing the wrapping generation.
    fn advance_scope(&mut self) {
        self.scope = self.scope.wrapping_add(1);
    }

    /// Change the recipe target and invalidate bindings only when selection changes.
    pub(crate) fn select_recipe_model(&mut self, model: Option<u64>) {
        if self.recipe_model != model {
            self.recipe_model = model;
            self.advance_scope();
        }
    }

    /// Disarm persistence and clear transport state while retaining worker text and its selection
    /// for reconciliation.
    pub(super) fn reset_transport(&mut self) {
        self.debounce.disarm();
        *self = Self {
            scope: self.scope.wrapping_add(1),
            debounce: self.debounce,
            worker_selection: self.worker_selection.take(),
            worker_counts: self.worker_counts.take(),
            worker_caps: self.worker_caps.take(),
            ..Self::default()
        };
    }

    /// Subscribe to expiration messages for the currently armed settings delay.
    pub(crate) fn subscription(&self) -> iced::Subscription<super::Message> {
        self.debounce
            .subscription()
            .map(super::Message::DebounceElapsed)
    }

    /// Arm the trailing timer or cancel it for an immediate flush.
    fn schedule(&mut self, cadence: EditCadence) -> EditSchedule {
        match cadence {
            EditCadence::Debounced => {
                EditSchedule::Debounce(self.debounce.arm(PERSIST_DEBOUNCE_MS))
            }
            EditCadence::Immediate => {
                self.debounce.disarm();
                EditSchedule::FlushNow
            }
        }
    }

    /// Prefer the draft's text sizes and fall back to authoritative typography without a draft.
    pub fn typography(
        &self,
        authoritative: crate::view_model::Typography,
    ) -> crate::view_model::Typography {
        self.draft
            .as_ref()
            .map_or(authoritative, |draft| crate::view_model::Typography {
                primary: draft.ui.fontsize,
                secondary: draft.ui.secondaryfontsize,
                monospace: draft.ui.monofontsize,
                text_input: draft.ui.textinputfontsize,
            })
    }

    /// Stage batch counts or caps against the current selection unless training is locked or
    /// settings unavailable.
    pub(crate) fn edit_worker_text(&mut self, counts: bool, value: String) -> Result<(), String> {
        if self.execution_edit_locked[TRAIN_EXECUTION_SLOT] {
            return Err("Worker settings are locked during training.".into());
        }
        let draft = self.draft.as_ref().ok_or("Settings unavailable")?;
        self.worker_selection
            .get_or_insert_with(|| WorkerSelection::capture(draft));
        self.worker_submitted = false;
        if counts {
            self.worker_counts = Some(value);
        } else {
            self.worker_caps = Some(value);
        }
        Ok(())
    }

    /// Mark existing worker text for retirement after a successful save.
    pub(crate) fn submitted_workers(&mut self) {
        self.worker_submitted = self.worker_selection.is_some();
    }

    /// Discard both worker text fields and their captured selection.
    fn clear_worker_draft(&mut self) {
        self.worker_selection = None;
        self.worker_counts = None;
        self.worker_caps = None;
        self.worker_submitted = false;
    }

    /// Drop saved worker text or invalidate it when its underlying selection changes.
    fn reconcile_workers(&mut self, candidate: Option<&GuiSettingsState>, saved: bool) {
        if (saved && self.worker_submitted)
            || self.worker_selection.as_ref().is_some_and(|selection| {
                candidate.is_some_and(|settings| *selection != WorkerSelection::capture(settings))
            })
        {
            self.clear_worker_draft();
        }
    }

    /// Check worker policy before installing the candidate, clearing stale text on direct overrides
    /// of inferred paths.
    fn accept_edit(&mut self, candidate: GuiSettingsState) -> Result<(), String> {
        self.require_worker_policy(&candidate)?;
        // A direct local override can precede the native reply switching
        // mode. Only a reply may refresh derived paths for the same directory.
        let next = &candidate.workflows.train;
        if next.usecompileddirectorydefaults
            && self.draft.as_ref().is_some_and(|before| {
                let prior = &before.workflows.train.request;
                prior.traincompiledpath != next.request.traincompiledpath
                    || prior.valcompiledpath != next.request.valcompiledpath
            })
        {
            self.clear_worker_draft();
        } else {
            self.reconcile_workers(Some(&candidate), false);
        }
        self.draft = Some(candidate);
        Ok(())
    }

    /// Reject incompatible worker allocations, normalization and transport combinations or
    /// execution lanes outside the logical range.
    fn require_worker_policy(&self, candidate: &GuiSettingsState) -> Result<(), String> {
        let next = &candidate.workflows.train.request;
        let current = &self
            .draft
            .as_ref()
            .ok_or("Settings unavailable")?
            .workflows
            .train
            .request;
        if (next.deviceids != current.deviceids
            || next.workerdevices != current.workerdevices
            || next.batchsize != current.batchsize)
            && (!next.rankbatches.is_empty()
                || !next.rankcaps.is_empty()
                || (self.worker_selection.is_some() && !self.worker_submitted))
        {
            return Err(
                "Clear both worker fields and apply before changing the batch or GPU membership."
                    .into(),
            );
        }
        if next.normalization == crate::generated::TrainingNormalization::AlternateCardGlobal
            && !crate::generated::training_local_exchange(
                next.transport,
                !next.workerdevices.is_empty(),
            )
        {
            return Err(
                "Turn off alternating BatchNorm before changing the workers or transport.".into(),
            );
        }
        if next.executionlanes < 0 || next.executionlanes > next.lanes {
            return Err("Set execution lanes between zero and the logical lane count.".into());
        }
        Ok(())
    }

    /// Install authoritative draft and Live target values, reconciling worker and recipe
    /// selections.
    fn replace_draft(&mut self, snapshot: Option<&SettingsUiState>, saved: bool) {
        let state = snapshot.map(|snapshot| &snapshot.settingsstate);
        self.reconcile_workers(state, saved);
        self.live_target = snapshot.map(SettingsUiState::live_slot_target);
        self.draft = state.cloned();
        self.reconcile_recipe_scope();
    }

    /// Borrow the installed Live target only when its slot still matches the draft.
    pub(crate) fn live_slot_target(&self) -> Option<&LiveSlotTarget> {
        let live = &self.draft.as_ref()?.workflows.live;
        self.live_target
            .as_ref()
            .filter(|target| target.slot == live.slot)
    }

    /// Require the target to match both draft selection and installed slot membership.
    pub(crate) fn matches_live_target(
        &self,
        target: &LiveSlotTarget,
        installed: Option<&SettingsUiState>,
    ) -> bool {
        self.live_slot_target() == Some(target)
            && installed.is_some_and(|snapshot| snapshot.live_slot_target() == *target)
    }

    /// Invalidate old bindings on every installation and replace the draft only without pending
    /// local changes.
    pub fn install(&mut self, snapshot: &SettingsUiState) {
        self.advance_scope();
        if !self.has_local_edits() {
            self.replace_draft(Some(snapshot), false);
        }
    }

    /// Apply a single generated field edit through grouped queue admission.
    pub fn edit(
        &mut self,
        cadence: EditCadence,
        apply: impl FnOnce(&mut GuiSettingsState) -> SettingsChange,
    ) -> Result<EditSchedule, String> {
        self.edit_group(cadence, |draft| [apply(draft)])
    }

    /// Report whether a lane replacement or membership transaction is waiting.
    fn queued_transaction(&self) -> bool {
        self.queued_lanes.is_some() || self.queued_model_count.is_some()
    }

    /// Check for unsent field changes or training transactions.
    fn queued_work(&self) -> bool {
        !self.queued.is_empty() || self.queued_transaction()
    }

    /// Return the field limit applicable with or without a pending training transaction.
    fn queue_capacity(&self) -> usize {
        if self.queued_transaction() {
            crate::generated::SETTINGS_UPDATE_CAPACITY
        } else {
            crate::generated::SETTINGS_EDIT_CAPACITY
        }
    }

    /// Stage generated changes together and reject the whole group on admission failure.
    pub fn edit_group<Updates>(
        &mut self,
        cadence: EditCadence,
        apply: impl FnOnce(&mut GuiSettingsState) -> Updates,
    ) -> Result<EditSchedule, String>
    where
        Updates: IntoIterator<Item = SettingsChange>,
    {
        self.try_edit_group(cadence, |draft| {
            apply(draft).into_iter().map(GroupEdit::Generated)
        })
    }

    /// Validate a candidate atomically, retaining queue positions and reporting bound conversion
    /// failures before lock refusal.
    fn try_edit_group<Updates>(
        &mut self,
        cadence: EditCadence,
        apply: impl FnOnce(&mut GuiSettingsState) -> Updates,
    ) -> Result<EditSchedule, String>
    where
        Updates: Iterator<Item = GroupEdit>,
    {
        let mut candidate = self
            .draft
            .clone()
            .ok_or_else(|| "settings draft is not installed".to_owned())?;
        let updates = apply(&mut candidate);
        // Scalar, paired and workflow groups fit inline. Each placement keeps
        // its original queue position until the whole group has been admitted.
        let mut inline = [const { None }; 8];
        let mut large = Vec::new();
        let capacity = updates
            .size_hint()
            .1
            .unwrap_or(usize::MAX)
            .min(crate::generated::SETTINGS_EDIT_CAPACITY + 1);
        let placements: &mut [Option<(SettingsChange, Option<usize>)>] = if capacity <= inline.len()
        {
            &mut inline[..capacity]
        } else {
            large.resize_with(capacity, || None);
            &mut large
        };
        let mut additions = 0;
        let mut locked = false;
        for (index, edit) in updates.enumerate() {
            if index >= placements.len() {
                return Err("settings edit queue capacity exceeded".into());
            }
            let (id, invalid) = match &edit {
                GroupEdit::Generated(update) => {
                    if Self::execution_field_locked(update, self.execution_edit_locked) {
                        return Err("Execution settings are locked during admitted work.".into());
                    }
                    (
                        update.id(),
                        "settings edit group contains an invalid or duplicate field",
                    )
                }
                GroupEdit::Identity(id, _) => (
                    *id,
                    "settings identity group contains an invalid or duplicate field",
                ),
            };
            if id == 0
                || placements[..index]
                    .iter()
                    .flatten()
                    .any(|(prior, _)| prior.id() == id)
            {
                return Err(invalid.into());
            }
            let update = match edit {
                GroupEdit::Generated(update) => update,
                GroupEdit::Identity(id, value) => {
                    let update = crate::generated::apply_settings_field(&mut candidate, id, value)
                        .map_err(|error| format!("settings identity edit failed: {error:?}"))?;
                    // Conversion errors anywhere in a bound group precede lock refusal.
                    locked |= Self::execution_field_locked(&update, self.execution_edit_locked);
                    update
                }
            };
            let position = self.queued.iter().position(|queued| queued.id() == id);
            additions += usize::from(position.is_none());
            placements[index] = Some((update, position));
        }
        if locked {
            return Err("Execution settings are locked during admitted work.".into());
        }
        if self.queued.len() + additions > self.queue_capacity() {
            return Err("settings edit queue capacity exceeded".into());
        }
        self.accept_edit(candidate)?;
        self.queued.reserve(additions);
        for (update, position) in placements.iter_mut().filter_map(Option::take) {
            if let Some(index) = position {
                self.queued[index] = update;
            } else {
                self.queued.push(update);
            }
        }
        Ok(self.schedule(cadence))
    }

    /// Edit the selected model or shared recipe, rejecting unavailable targets and unsettled
    /// membership.
    pub fn edit_recipe(
        &mut self,
        edit: crate::generated::TrainRecipeSettingsEdit,
    ) -> Result<EditSchedule, String> {
        if self.training_membership_pending() {
            return Err("Model membership is updating.".into());
        }
        if let Some(id) = self.recipe_model {
            let mut configuration = self
                .draft
                .as_ref()
                .ok_or("Settings unavailable")?
                .workflows
                .train
                .request
                .laneconfiguration
                .clone();
            let recipe = &mut configuration
                .models
                .iter_mut()
                .find(|entry| entry.modelid == id)
                .ok_or("Selected model is unavailable")?
                .recipe;
            edit.apply(recipe);
            self.replace_training_lanes(configuration)
        } else {
            self.edit_group(EditCadence::Debounced, |draft| {
                crate::generated::edit_relation_workflowstrainrequestrecipe(draft, edit)
            })
        }
    }

    /// Queue an immediate lane replacement unless locked, over capacity or awaiting a membership
    /// reply.
    pub fn replace_training_lanes(
        &mut self,
        value: crate::generated::TrainLaneConfiguration,
    ) -> Result<EditSchedule, String> {
        if self.queued.len() > crate::generated::SETTINGS_UPDATE_CAPACITY {
            return Err("Settings transaction capacity exceeded.".into());
        }
        if self.execution_edit_locked[TRAIN_EXECUTION_SLOT] {
            return Err("Training configuration is locked during an admitted run.".into());
        }
        if self.model_count_in_flight {
            return Err("Model membership is updating.".into());
        }
        let draft = self
            .draft
            .as_mut()
            .ok_or("settings draft is not installed")?;
        draft.workflows.train.request.laneconfiguration = value.clone();
        self.queued_lanes = Some(value);
        self.advance_scope();
        Ok(self.schedule(EditCadence::Immediate))
    }

    /// Apply stable field identities and values as one validated transaction.
    pub fn edit_fields(
        &mut self,
        cadence: EditCadence,
        edits: impl IntoIterator<Item = (u64, SettingsFieldValue)>,
    ) -> Result<EditSchedule, String> {
        self.apply_fields(cadence, edits.into_iter())
    }

    /// Refresh editor and execution gates at delivery without disturbing queued transactions.
    /// Navigation or a modal can invalidate an edit between emission and delivery.
    pub(crate) fn prepare_workspace_edits(
        &mut self,
        application: &crate::view_model::ApplicationModel,
        page: Option<FeatureId>,
    ) {
        self.execution_edit_locked = application.execution_edit_locks();
        self.active_editor = page.filter(|_| application.settings_edit_available());
    }

    /// Reject empty, stale or wrong-page bindings before applying the group.
    pub fn edit_bound_fields(
        &mut self,
        workflow: FeatureId,
        cadence: EditCadence,
        edits: Vec<FieldEdit>,
    ) -> Result<EditSchedule, String> {
        if self.active_editor != Some(workflow) {
            return Err("Settings editing is unavailable on this page.".into());
        }
        if edits.is_empty() {
            return Err("A settings transaction requires at least one edit.".into());
        }
        let scope = self.scope();
        let edits = edits
            .into_iter()
            .map(|edit| edit.into_parts(workflow, scope))
            .collect::<Result<Vec<_>, _>>()?;
        self.apply_fields(cadence, edits.into_iter())
    }

    /// Convert identified values against a candidate draft and admit all changes together.
    fn apply_fields(
        &mut self,
        cadence: EditCadence,
        edits: impl Iterator<Item = (u64, SettingsFieldValue)>,
    ) -> Result<EditSchedule, String> {
        self.try_edit_group(cadence, |_| {
            edits.map(|(id, value)| GroupEdit::Identity(id, value))
        })
    }

    /// Identify a pending change to the active workspace.
    fn is_navigation(change: &SettingsChange) -> bool {
        change.id() == crate::generated::constraint_currentview().stable_field_id
    }

    /// Prefer the draft route only while a queued or submitted navigation change remains unsettled.
    pub(crate) fn effective_route(&self, authoritative: FeatureId) -> FeatureId {
        if (self.route_in_flight || self.queued.iter().any(Self::is_navigation))
            && let Some(draft) = &self.draft
        {
            draft.currentview
        } else {
            authoritative
        }
    }

    /// Take one bounded request when idle, retaining locked or excess changes for a later flush.
    pub fn take_request(
        &mut self,
        submission_available: ExecutionSettingsMask,
    ) -> Option<SettingsUpdateRequest> {
        if self.update_in_flight {
            return None;
        }
        let locked = submission_available.map(|available| !available);
        let train_locked = locked[TRAIN_EXECUTION_SLOT];
        let updates: Vec<_> = self
            .queued
            .extract_if(.., |update| !Self::execution_field_locked(update, locked))
            .take(crate::generated::SETTINGS_UPDATE_CAPACITY)
            .inspect(|change| self.route_in_flight |= Self::is_navigation(change))
            .map(SettingsChange::into_wire)
            .collect();
        let laneconfiguration = if train_locked {
            None
        } else {
            self.queued_lanes.take()
        };
        let trainingmodelcount = if train_locked {
            None
        } else {
            self.queued_model_count.take()
        };
        self.flush_deferred = self.queued_work();
        if updates.is_empty() && laneconfiguration.is_none() && trainingmodelcount.is_none() {
            return None;
        }
        self.update_in_flight = true;
        self.model_count_in_flight = trainingmodelcount.is_some()
            || laneconfiguration.as_ref().is_some_and(|configuration| {
                configuration.mode != crate::generated::TrainLaneMode::SharedGradients
                    && configuration.models.is_empty()
            });
        Some(SettingsUpdateRequest {
            updates,
            laneconfiguration,
            trainingmodelcount,
            liveslot: self
                .live_target
                .as_ref()
                .map(|s| s.slot)
                .filter(|&slot| slot != 0),
            livemembershipversion: self.live_target.as_ref().map_or(0, |s| s.membershipversion),
        })
    }

    /// Report queued or in-flight changes to training model membership.
    pub fn training_membership_pending(&self) -> bool {
        self.model_count_in_flight || self.queued_model_count.is_some()
    }

    /// Report whether a previous submission left changes waiting.
    pub fn has_deferred_flush(&self) -> bool {
        self.flush_deferred
    }

    /// Queue a positive model count within capacity and no smaller than execution lanes, leaving
    /// membership and recipes to the reply.
    pub fn resize_training_models(&mut self, count: u32) -> Result<EditSchedule, String> {
        if self.execution_edit_locked[TRAIN_EXECUTION_SLOT] {
            return Err("Training configuration is locked during an admitted run.".into());
        }
        if count == 0 || count as usize > crate::generated::TRAINING_MODEL_CAPACITY {
            return Err("Invalid native model count.".into());
        }
        if self.queued.len() > crate::generated::SETTINGS_UPDATE_CAPACITY {
            return Err("settings transaction capacity exceeded".into());
        }
        let draft = self
            .draft
            .as_mut()
            .ok_or("settings draft is not installed")?;
        if draft.workflows.train.request.executionlanes > count as i32 {
            return Err("Reduce the execution lane count before removing models.".into());
        }
        // Membership, seeds, IDs and recipe copies arrive only in the native reply.
        draft.workflows.train.request.lanes = count as i32;
        self.queued
            .retain(|update| update.id() != field_lanes::FIELD.id);
        self.advance_scope();
        self.queued_model_count = Some(count);
        Ok(self.schedule(EditCadence::Immediate))
    }

    /// Check the update's optional execution slot against current locks.
    fn execution_field_locked(change: &SettingsChange, locked: ExecutionSettingsMask) -> bool {
        change.field.execution_slot.is_some_and(|slot| locked[slot])
    }

    /// Return to shared recipe editing if the selected model disappears.
    fn reconcile_recipe_scope(&mut self) {
        if self.recipe_model.is_some_and(|id| {
            self.draft.as_ref().is_none_or(|draft| {
                !draft
                    .workflows
                    .train
                    .request
                    .laneconfiguration
                    .models
                    .iter()
                    .any(|entry| entry.modelid == id)
            })
        }) {
            self.select_recipe_model(None);
        }
    }

    /// Accept a reply while preserving newer queued changes and reconciling native model
    /// membership.
    pub fn settle_success(&mut self, authoritative: &SettingsUiState) {
        self.advance_scope();
        self.save_failed = false;
        self.update_in_flight = false;
        self.route_in_flight = false;
        if self.model_count_in_flight {
            if let Some(draft) = &mut self.draft {
                draft.workflows.train.request.laneconfiguration = authoritative
                    .settingsstate
                    .workflows
                    .train
                    .request
                    .laneconfiguration
                    .clone();
                if self.queued_model_count.is_none() {
                    draft.workflows.train.request.lanes =
                        authoritative.settingsstate.workflows.train.request.lanes;
                }
            }
            self.model_count_in_flight = false;
        }
        if !self.queued_work() {
            self.replace_draft(Some(authoritative), true);
        } else {
            self.reconcile_recipe_scope();
        }
    }

    /// Discard pending transactions and restore available authoritative settings with failure
    /// indicated.
    pub fn settle_failure(&mut self, authoritative: Option<&SettingsUiState>) {
        self.replace_authoritative(authoritative, true);
    }

    /// Invalidate bindings, clear submissions and timers, and replace the draft from optional
    /// authoritative state.
    pub(super) fn replace_authoritative(
        &mut self,
        authoritative: Option<&SettingsUiState>,
        failed: bool,
    ) {
        self.advance_scope();
        self.save_failed = failed;
        self.update_in_flight = false;
        self.route_in_flight = false;
        self.flush_deferred = false;
        self.queued.clear();
        self.queued_lanes = None;
        self.queued_model_count = None;
        self.model_count_in_flight = false;
        self.debounce.disarm();
        self.worker_submitted = false;
        self.replace_draft(authoritative, false);
    }

    /// Report whether queued or dispatched settings changes remain unsettled.
    pub fn has_local_edits(&self) -> bool {
        self.update_in_flight || self.queued_work()
    }

    /// Report whether a settings update is awaiting a reply.
    pub fn update_in_flight(&self) -> bool {
        self.update_in_flight
    }

    #[cfg(test)]
    pub fn queued_len(&self) -> usize {
        self.queued.len()
    }

    /// Dismiss preferences and reset confirmation without dropping queued edits.
    pub fn close(&mut self) {
        self.open = false;
        self.reset_confirmation = false;
    }

    /// Read the workspace performance preference, hiding diagnostics without a draft.
    pub fn diagnostics_visible(&self) -> bool {
        self.draft
            .as_ref()
            .is_some_and(|draft| draft.ui.showworkspaceperformance)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn assert_training_lanes(
        model: &SettingsModel,
        expected: &crate::generated::TrainLaneConfiguration,
    ) {
        assert_eq!(
            &model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .laneconfiguration,
            expected
        );
    }

    fn settings_snapshot() -> SettingsUiState {
        crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
                _ => None,
            })
            .unwrap()
    }

    #[test]
    fn generated_helpers_mutate_the_single_typed_draft_and_coalesce_by_field() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        assert_eq!(
            model.queued.capacity(),
            crate::generated::SETTINGS_EDIT_CAPACITY
        );
        model.install(&snapshot);
        let first = model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uidarkmode(draft, true)
            })
            .unwrap();
        let second = model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uidarkmode(draft, false)
            })
            .unwrap();
        assert!(matches!(first, EditSchedule::Debounce(_)));
        assert!(matches!(second, EditSchedule::Debounce(_)));
        assert_eq!(model.queued_len(), 1);
        assert!(!model.draft.as_ref().unwrap().ui.darkmode);
        let request = model.take_request([true; 3]).unwrap();
        assert_eq!(request.updates.len(), 1);
        assert_eq!(
            request.updates[0].path,
            crate::generated::update_uidarkmode(false).path
        );
    }

    #[test]
    fn grouped_edits_commit_the_typed_draft_and_queue_atomically() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let original = model.draft.clone().unwrap();
        assert!(
            model
                .edit_group(EditCadence::Debounced, |draft| {
                    let first = crate::generated::edit_uidarkmode(draft, true);
                    let duplicate = crate::generated::edit_uidarkmode(draft, false);
                    [first, duplicate]
                })
                .is_err()
        );
        assert_eq!(model.draft, Some(original));
        assert_eq!(model.queued_len(), 0);

        model
            .edit_group(EditCadence::Immediate, |draft| {
                [
                    crate::generated::edit_uidarkmode(draft, true),
                    crate::generated::edit_uishowworkspaceperformance(draft, true),
                ]
            })
            .unwrap();
        assert!(model.draft.as_ref().unwrap().ui.darkmode);
        assert!(model.draft.as_ref().unwrap().ui.showworkspaceperformance);
        assert_eq!(model.queued_len(), 2);
    }

    #[test]
    fn identity_edits_are_typed_atomic_mutability_aware_and_canonical() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let leaf = |path: &str| {
            crate::generated::SETTINGS_LEAVES
                .iter()
                .find(|leaf| leaf.path == path)
                .unwrap()
        };
        let artifact = crate::generated::MODEL_ARTIFACT_DIALOGS.first().unwrap();
        model
            .edit_fields(
                EditCadence::Debounced,
                [(
                    artifact.stable_field_id,
                    SettingsFieldValue::String("/tmp/model.pth".into()),
                )],
            )
            .unwrap();
        assert_eq!(
            crate::generated::read_settings_field(
                model.draft.as_ref().unwrap(),
                artifact.stable_field_id,
            ),
            Ok(SettingsFieldValue::String("/tmp/model.pth".into()))
        );
        assert_eq!(model.queued[0].field.path, artifact.field_path);

        let dark = leaf("ui.dark_mode");
        model
            .edit_fields(
                EditCadence::Immediate,
                [(dark.stable_field_id, SettingsFieldValue::Bool(true))],
            )
            .unwrap();
        assert!(model.draft.as_ref().unwrap().ui.darkmode);

        let immutable = leaf("workflows.explore.class_catalog_identity");
        assert!(
            crate::generated::read_settings_field(
                model.draft.as_ref().unwrap(),
                immutable.stable_field_id
            )
            .is_ok()
        );
        let before = model.draft.clone();
        let queued = model.queued.clone();
        for grouped in [
            leaf("workflows.train.request.recipe.optimizer"),
            leaf("workflows.train.request.recipe.lr"),
        ] {
            let id = grouped.stable_field_id;
            let value =
                crate::generated::read_settings_field(before.as_ref().unwrap(), id).unwrap();
            let edits = [
                (dark.stable_field_id, SettingsFieldValue::Bool(false)),
                (id, value),
            ];
            assert!(model.edit_fields(EditCadence::Debounced, edits).is_err());
            assert_eq!(model.draft, before);
            assert_eq!(model.queued, queued);
        }
        for edits in [
            [(0, SettingsFieldValue::Bool(true))],
            [(immutable.stable_field_id, SettingsFieldValue::U64(7))],
            [(
                dark.stable_field_id,
                SettingsFieldValue::String("wrong".into()),
            )],
            [(u64::MAX, SettingsFieldValue::Bool(true))],
        ] {
            assert!(model.edit_fields(EditCadence::Debounced, edits).is_err());
            assert_eq!(model.draft, before);
            assert_eq!(model.queued, queued);
        }
        assert!(
            model
                .edit_fields(
                    EditCadence::Debounced,
                    [
                        (dark.stable_field_id, SettingsFieldValue::Bool(false)),
                        (dark.stable_field_id, SettingsFieldValue::Bool(true)),
                    ],
                )
                .is_err()
        );
        assert_eq!(model.draft, before);
        assert_eq!(model.queued, queued);
    }

    #[test]
    fn bound_edits_recheck_ownership_constraints_and_current_admission_atomically() {
        use crate::generated::settings_access::{
            TrainDraft, field_workflows::field_train as train,
        };
        use std::borrow::Cow;

        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let application = crate::view_model::test_support::bootstrapped();
        let (epochs, directory) = {
            let state = model.draft.as_ref().unwrap();
            let draft = TrainDraft::new(state, true, model.scope());
            let epochs = draft.bind(train::field_request::field_epochs::FIELD);
            assert_eq!(epochs.constraint.minimum, Some(1.0));
            assert_eq!(epochs.id, epochs.constraint.stable_field_id);
            assert!(epochs.present());
            assert_eq!(epochs.workflows, &[FeatureId::Train]);
            assert!(matches!(epochs.value(), Cow::Borrowed(_)));
            assert!(epochs.edit(0).is_err());
            assert!(
                TrainDraft::new(state, false, model.scope())
                    .bind(train::field_request::field_epochs::FIELD)
                    .edit(2)
                    .is_err()
            );
            let directory = draft.bind(train::field_compiled_dataset_dir::FIELD);
            assert_eq!(directory.dialog.unwrap().stable_field_id, directory.id);
            assert!(directory.constraint.maximum_bytes > 0);
            let limit = directory.constraint.maximum_bytes;
            assert!(directory.edit("a".repeat(limit)).is_ok());
            assert!(directory.edit("é".repeat(limit / 2 + 1)).is_err());
            (epochs.editor(), directory.editor())
        };
        let changes = || vec![epochs(4).unwrap(), directory("/next".into()).unwrap()];
        let before = model.draft.clone();
        let cadence = EditCadence::Debounced;
        model.prepare_workspace_edits(&application, Some(FeatureId::Validate));
        assert!(
            model
                .edit_bound_fields(FeatureId::Validate, cadence, changes())
                .is_err()
        );
        model.prepare_workspace_edits(&application, Some(FeatureId::Train));
        model.execution_edit_locked[TRAIN_EXECUTION_SLOT] = true;
        assert!(
            model
                .edit_bound_fields(FeatureId::Train, cadence, changes())
                .is_err()
        );
        model.execution_edit_locked[TRAIN_EXECUTION_SLOT] = false;
        assert!(
            model
                .edit_bound_fields(
                    FeatureId::Train,
                    cadence,
                    vec![epochs(2).unwrap(), epochs(3).unwrap()]
                )
                .is_err()
        );
        assert_eq!(model.draft, before);
        assert!(!model.has_local_edits());
        assert!(matches!(
            model.edit_bound_fields(FeatureId::Train, cadence, changes()),
            Ok(EditSchedule::Debounce(_))
        ));
        assert_eq!(
            model.draft.as_ref().unwrap().workflows.train.request.epochs,
            4
        );
        assert_eq!(model.queued_len(), 2);
        model.reset_transport();
        model.install(&snapshot);
        model.prepare_workspace_edits(&application, Some(FeatureId::Train));
        let current = TrainDraft::new(model.draft.as_ref().unwrap(), true, model.scope())
            .bind(train::field_request::field_epochs::FIELD)
            .edit(8)
            .unwrap();
        assert!(
            model
                .edit_bound_fields(
                    FeatureId::Train,
                    cadence,
                    vec![current, directory("/stale".into()).unwrap()]
                )
                .is_err()
        );
        assert_eq!(model.draft, before);
        assert!(!model.has_local_edits());
    }

    #[test]
    fn numeric_actions_preserve_integer_precision_and_admit_paired_changes_together() {
        use crate::generated::settings_access::{
            TrainDraft, field_workflows::field_train::field_request as request,
        };

        let mut model = SettingsModel::default();
        model.install(&settings_snapshot());
        model.prepare_workspace_edits(
            &crate::view_model::test_support::bootstrapped(),
            Some(FeatureId::Train),
        );
        let draft = TrainDraft::new(model.draft.as_ref().unwrap(), true, model.scope());
        let batch = draft.bind(request::field_batch_size::FIELD).editor();
        let decay = draft.bind(request::field_ema_decay::FIELD).editor();
        let lanes = draft.bind(request::field_lanes::FIELD).editor();
        let execution = draft.bind(request::field_execution_lanes::FIELD).editor();
        for value in [f64::NAN, f64::INFINITY, f64::NEG_INFINITY, -0.01, 1.01] {
            assert!(decay(value).is_err());
        }
        let before = model.draft.clone();
        let feature = FeatureId::Train;
        let cadence = EditCadence::Immediate;
        assert!(
            model
                .edit_bound_fields(
                    feature,
                    cadence,
                    vec![execution(3).unwrap(), lanes(2).unwrap()]
                )
                .is_err()
        );
        assert_eq!(model.draft, before);
        assert!(!model.has_local_edits());
        let count = (1_u64 << 53) + 1;
        let edits = vec![
            batch(count).unwrap(),
            decay(0.625).unwrap(),
            execution(3).unwrap(),
            lanes(4).unwrap(),
        ];
        assert_eq!(
            model.edit_bound_fields(feature, cadence, edits),
            Ok(EditSchedule::FlushNow)
        );
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(request.batchsize, count);
        assert_eq!(request.emadecay, 0.625);
        assert_eq!((request.executionlanes, request.lanes), (3, 4));
        let saved = model.take_request([true; 3]).unwrap();
        assert_eq!(
            saved.updates[0],
            crate::generated::update_workflowstrainrequestbatchsize(count)
        );
    }

    #[test]
    fn optional_presence_and_owned_defaults_do_not_create_draft_parents() {
        use crate::generated::settings_access::{
            PredictDraft,
            field_workflows::field_predict::field_request::field_deployment as deployment,
        };
        use std::borrow::Cow;

        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        model.prepare_workspace_edits(
            &crate::view_model::test_support::bootstrapped(),
            Some(FeatureId::Predict),
        );
        let draft = PredictDraft::new(model.draft.as_ref().unwrap(), true, model.scope());
        let present = draft.bind(deployment::FIELD);
        let calibration = draft.bind(deployment::field_calibration::FIELD);
        let path = draft.bind(deployment::field_calibration::field_path::FIELD);
        assert!(
            !*present.value() && !present.present() && !calibration.present() && !path.present()
        );
        let fallback = path.value();
        assert!(matches!(&fallback, Cow::Owned(_)));
        assert_eq!(
            fallback.as_str(),
            crate::generated::default_deploymentcalibration()
                .unwrap()
                .path
        );
        assert_ne!(present.id, calibration.id);
        assert_ne!(calibration.id, path.id);
        assert_eq!(model.draft.as_ref(), Some(&snapshot.settingsstate));
        let edit = path.edit("/calibration/frames".into()).unwrap();
        let apply = |model: &mut SettingsModel, change| {
            model
                .edit_bound_fields(FeatureId::Predict, EditCadence::Immediate, vec![change])
                .unwrap()
        };
        assert_eq!(apply(&mut model, edit), EditSchedule::FlushNow);
        let draft = PredictDraft::new(model.draft.as_ref().unwrap(), true, model.scope());
        assert!(draft.bind(deployment::FIELD).present());
        assert!(draft.bind(deployment::field_calibration::FIELD).present());
        let path = draft.bind(deployment::field_calibration::field_path::FIELD);
        assert!(matches!(path.value(), Cow::Borrowed(_)));
        assert_eq!(path.value().as_str(), "/calibration/frames");
        let disable = draft
            .bind(deployment::field_calibration::FIELD)
            .edit(false)
            .unwrap();
        apply(&mut model, disable);
        let deployment = model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .predict
            .request
            .deployment
            .as_ref()
            .unwrap();
        assert!(deployment.calibration.is_none());
    }

    #[test]
    fn execution_scope_is_inherited_only_by_the_admitted_request_and_its_selectors() {
        use crate::generated::settings_access::field_workflows::{
            field_predict as predict, field_train as train, field_validate as validate,
        };
        use crate::generated::{PREDICT_EXECUTION_SLOT, VALIDATE_EXECUTION_SLOT};
        for field in [
            train::field_model_source::FIELD.leaf,
            train::field_model_input::FIELD.leaf,
            train::field_compiled_dataset_dir::FIELD.leaf,
            train::field_use_compiled_directory_defaults::FIELD.leaf,
            train::field_request::field_recipe::field_lr::FIELD.leaf,
        ] {
            assert_eq!(field.execution_slot, Some(TRAIN_EXECUTION_SLOT));
        }
        assert_eq!(
            validate::field_request::field_batch_size::FIELD
                .leaf
                .execution_slot,
            Some(VALIDATE_EXECUTION_SLOT)
        );
        assert_eq!(
            predict::field_request::field_deployment::field_calibration::field_path::FIELD
                .leaf
                .execution_slot,
            Some(PREDICT_EXECUTION_SLOT)
        );
        for field in [
            train::field_dataset_source_dir::FIELD.leaf,
            train::field_output::field_automatic::FIELD.leaf,
            validate::field_model_input::FIELD.leaf,
            predict::field_model_source::FIELD.leaf,
        ] {
            assert_eq!(field.execution_slot, None);
        }
    }

    fn occupied_queue(capacity: usize, except: u64) -> Vec<SettingsChange> {
        let queued: Vec<_> = crate::generated::SETTINGS_LEAVES
            .iter()
            .filter(|leaf| leaf.stable_field_id != except)
            .take(capacity)
            .map(|field| SettingsChange {
                field,
                value: crate::application_codec::Value::Null,
            })
            .collect();
        assert_eq!(queued.len(), capacity);
        queued
    }

    #[test]
    fn identity_groups_preserve_first_edit_order_and_conversion_error_precedence() {
        use crate::generated::settings_access::{
            field_ui, field_workflows::field_train::field_request,
        };
        let mut model = SettingsModel::default();
        model.install(&settings_snapshot());
        let dark = field_ui::field_dark_mode::FIELD.id;
        let performance = field_ui::field_show_workspace_performance::FIELD.id;
        let epochs = field_request::field_epochs::FIELD.id;
        model
            .edit_fields(
                EditCadence::Immediate,
                [(dark, SettingsFieldValue::Bool(false))],
            )
            .unwrap();
        model
            .edit_fields(
                EditCadence::Immediate,
                [
                    (performance, SettingsFieldValue::Bool(true)),
                    (dark, SettingsFieldValue::Bool(true)),
                ],
            )
            .unwrap();
        let before = model.draft.clone();
        model.execution_edit_locked[TRAIN_EXECUTION_SLOT] = true;
        let valid =
            crate::generated::read_settings_field(before.as_ref().unwrap(), epochs).unwrap();
        for (id, detail) in [
            (dark, "settings identity edit failed:"),
            (
                epochs,
                "settings identity group contains an invalid or duplicate field",
            ),
        ] {
            let error = model
                .edit_fields(
                    EditCadence::Immediate,
                    [
                        (epochs, valid.clone()),
                        (id, SettingsFieldValue::String("invalid".into())),
                    ],
                )
                .unwrap_err();
            assert!(error.starts_with(detail), "{error}");
            assert_eq!(model.draft, before);
        }
        assert_eq!(
            model.take_request([true; 3]).unwrap().updates,
            vec![
                crate::generated::update_uidarkmode(true),
                crate::generated::update_uishowworkspaceperformance(true),
            ]
        );
    }

    #[test]
    fn identity_group_capacity_is_checked_after_coalescing() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        use crate::generated::settings_access::field_ui;
        let dark = field_ui::field_dark_mode::FIELD.leaf;
        let other = field_ui::field_show_workspace_performance::FIELD.leaf;
        model.queued = occupied_queue(
            crate::generated::SETTINGS_EDIT_CAPACITY,
            other.stable_field_id,
        );
        assert!(
            model
                .edit_fields(
                    EditCadence::Immediate,
                    [(dark.stable_field_id, SettingsFieldValue::Bool(true))],
                )
                .is_ok()
        );
        let before = model.draft.clone();
        assert!(
            model
                .edit_fields(
                    EditCadence::Immediate,
                    [(other.stable_field_id, SettingsFieldValue::Bool(true))],
                )
                .is_err()
        );
        assert_eq!(model.draft, before);
    }

    #[test]
    fn stale_debounce_generations_do_not_flush_and_immediate_edits_do() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let EditSchedule::Debounce(stale) = model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uiuiscale(draft, 1.1)
            })
            .unwrap()
        else {
            panic!("debounced edit")
        };
        let EditSchedule::Debounce(current) = model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uifontsize(draft, 16.0)
            })
            .unwrap()
        else {
            panic!("debounced edit")
        };
        assert!(model.resize_training_models(0).is_err());
        assert_eq!(model.debounce.pending(), Some((current, 450)));
        assert!(!model.debounce.expire(stale));
        assert!(model.debounce.expire(current));
        assert_eq!(
            model
                .edit(EditCadence::Immediate, |draft| {
                    crate::generated::edit_currentview(draft, crate::generated::FeatureId::Explore)
                })
                .unwrap(),
            EditSchedule::FlushNow
        );
    }

    #[test]
    fn later_edits_survive_one_in_flight_request_and_failure_rolls_back() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        model
            .edit(EditCadence::Immediate, |draft| {
                crate::generated::edit_uidarkmode(draft, true)
            })
            .unwrap();
        let request = model.take_request([true; 3]).unwrap();
        assert_eq!(request.updates.len(), 1);
        model
            .edit(EditCadence::Immediate, |draft| {
                crate::generated::edit_uishowworkspaceperformance(draft, true)
            })
            .unwrap();
        assert!(model.take_request([true; 3]).is_none());
        model.settle_success(&snapshot);
        assert_eq!(model.queued_len(), 1);
        assert!(model.draft.as_ref().unwrap().ui.showworkspaceperformance);
        assert!(model.take_request([true; 3]).is_some());
        model.settle_failure(Some(&snapshot));
        assert!(!model.has_local_edits());
        assert_eq!(model.draft, Some(snapshot.settingsstate));
    }

    #[test]
    fn diagnostics_visibility_tracks_the_current_typed_draft() {
        let mut snapshot = settings_snapshot();
        snapshot.settingsstate.ui.showworkspaceperformance = true;
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        assert!(model.diagnostics_visible());
        model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uishowworkspaceperformance(draft, false)
            })
            .unwrap();
        assert!(!model.diagnostics_visible());
    }

    #[test]
    fn workspace_aspect_uses_the_reflected_enum_and_generated_draft_helper() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        model
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_uiworkspaceaspectratio(
                    draft,
                    crate::generated::WorkspaceAspectRatio::Square,
                )
            })
            .unwrap();
        assert_eq!(
            model.draft.as_ref().unwrap().ui.workspaceaspectratio,
            crate::generated::WorkspaceAspectRatio::Square
        );
        let request = model.take_request([true; 3]).unwrap();
        assert_eq!(
            request.updates[0].path,
            crate::generated::update_uiworkspaceaspectratio(
                crate::generated::WorkspaceAspectRatio::Square
            )
            .path
        );
    }

    #[test]
    fn reconnect_installs_authoritative_typed_state_after_local_failure() {
        let mut authoritative = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&authoritative);
        model
            .edit(EditCadence::Immediate, |draft| {
                crate::generated::edit_uidarkmode(draft, true)
            })
            .unwrap();
        assert!(model.take_request([true; 3]).is_some());
        model.settle_failure(Some(&authoritative));
        assert_eq!(model.draft, Some(authoritative.settingsstate.clone()));

        authoritative.revision += 1;
        authoritative.settingsstate.ui.darkmode = true;
        model.install(&authoritative);
        assert_eq!(model.draft, Some(authoritative.settingsstate));
    }
    #[test]
    fn recipe_value_selection_and_reset_are_scoped_and_keep_overrides() {
        use crate::generated::*;
        let mut global = settings_snapshot()
            .settingsstate
            .workflows
            .train
            .request
            .recipe;
        edit_trainrecipesettings_lr(&mut global, 0.004);
        let mut model = global.clone();
        select_trainrecipesettings(&mut model, TrainOptimizerKind::SGD);
        assert_eq!(model.lr, 0.004);
        assert_eq!(model.lrencoder, 0.001);
        assert_eq!(model.lrscheduler, TrainLrSchedulerKind::UltralyticsLinear);
        reset_trainrecipesettings_lr(&mut model);
        assert_eq!(model.lr, 0.01);
        assert!(
            !model
                .overrides
                .overridden(TrainRecipeCatalogRelationField::Lr)
        );
        edit_trainrecipesettings_warmupbiaslr(&mut model, 0.25);
        reset_trainrecipesettings(&mut model);
        assert_eq!(model.optimizer, TrainOptimizerKind::SGD);
        assert_eq!(model.warmupbiaslr, 0.1);
        assert_eq!(global.lr, 0.004);
        assert_eq!(global.optimizer, TrainOptimizerKind::AdamW);
        let mut settings = settings_snapshot().settingsstate;
        settings.workflows.train.request.recipe = global;
        let resets = reset_relation_workflowstrainrequestrecipe(&mut settings);
        assert_eq!(resets.len(), TRAIN_RECIPE_CATALOG_RELATION.len());
        assert_eq!(settings.workflows.train.request.recipe.lr, 0.0001);
        assert_eq!(model.lr, 0.01);
    }

    #[test]
    fn detached_recipe_defaults_and_effective_values_match_every_catalog_field() {
        use crate::application_codec::{FromApplicationValue, IntoApplicationValue, Value};
        use crate::generated::*;
        let pristine = settings_snapshot()
            .settingsstate
            .workflows
            .train
            .request
            .recipe;
        for row in TRAIN_RECIPE_CATALOG {
            let mut recipe = pristine.clone();
            // Selection must replace stale unoverridden stored values using the catalog.
            recipe.lr = 7.0;
            recipe.warmupbiaslr = 8.0;
            select_trainrecipesettings(&mut recipe, row.optimizer);
            let Value::Object(mut expected) = row.clone().into_application_value() else {
                panic!("recipe catalog must be an object");
            };
            expected.push((
                "overrides".into(),
                pristine.overrides.clone().into_application_value(),
            ));
            let expected =
                TrainRecipeSettings::from_application_value(Value::Object(expected)).unwrap();
            assert_eq!(recipe, expected);
            assert_eq!(effective_trainrecipesettings_lr(&recipe), row.lr);
            assert_eq!(
                effective_trainrecipesettings_lrscheduler(&recipe),
                row.lrscheduler
            );
            assert_eq!(
                effective_trainrecipesettings_nesterov(&recipe),
                row.nesterov
            );
            let mut settings = settings_snapshot().settingsstate;
            settings.workflows.train.request.recipe = recipe.clone();
            let updates = reset_relation_workflowstrainrequestrecipe(&mut settings);
            assert_eq!(settings.workflows.train.request.recipe, recipe);
            assert_eq!(updates.len(), TRAIN_RECIPE_CATALOG_RELATION.len());
            for (update, fact) in updates.iter().zip(TRAIN_RECIPE_CATALOG_RELATION) {
                assert_eq!(update.field.path, fact.destination_path);
                assert_eq!(update.value, Value::Null);
            }
            let encoded = recipe.clone().into_application_value();
            assert_eq!(
                TrainRecipeSettings::from_application_value(encoded).unwrap(),
                recipe
            );
        }
    }

    #[test]
    fn recipe_field_operations_pin_effective_values_and_reset_only_their_field() {
        use crate::generated::*;
        type NumericOperations = (
            TrainRecipeCatalogRelationField,
            fn(&mut TrainRecipeSettings, f64),
            fn(&TrainRecipeSettings) -> f64,
            fn(&mut TrainRecipeSettings),
        );
        let operations: &[NumericOperations] = &[
            (
                TrainRecipeCatalogRelationField::Lr,
                edit_trainrecipesettings_lr,
                effective_trainrecipesettings_lr,
                reset_trainrecipesettings_lr,
            ),
            (
                TrainRecipeCatalogRelationField::LrEncoder,
                edit_trainrecipesettings_lrencoder,
                effective_trainrecipesettings_lrencoder,
                reset_trainrecipesettings_lrencoder,
            ),
            (
                TrainRecipeCatalogRelationField::LrComponentDecay,
                edit_trainrecipesettings_lrcomponentdecay,
                effective_trainrecipesettings_lrcomponentdecay,
                reset_trainrecipesettings_lrcomponentdecay,
            ),
            (
                TrainRecipeCatalogRelationField::EncoderLayerDecay,
                edit_trainrecipesettings_encoderlayerdecay,
                effective_trainrecipesettings_encoderlayerdecay,
                reset_trainrecipesettings_encoderlayerdecay,
            ),
            (
                TrainRecipeCatalogRelationField::Momentum,
                edit_trainrecipesettings_momentum,
                effective_trainrecipesettings_momentum,
                reset_trainrecipesettings_momentum,
            ),
            (
                TrainRecipeCatalogRelationField::WeightDecay,
                edit_trainrecipesettings_weightdecay,
                effective_trainrecipesettings_weightdecay,
                reset_trainrecipesettings_weightdecay,
            ),
            (
                TrainRecipeCatalogRelationField::WarmupEpochs,
                edit_trainrecipesettings_warmupepochs,
                effective_trainrecipesettings_warmupepochs,
                reset_trainrecipesettings_warmupepochs,
            ),
            (
                TrainRecipeCatalogRelationField::WarmupMomentum,
                edit_trainrecipesettings_warmupmomentum,
                effective_trainrecipesettings_warmupmomentum,
                reset_trainrecipesettings_warmupmomentum,
            ),
            (
                TrainRecipeCatalogRelationField::LrMinFactor,
                edit_trainrecipesettings_lrminfactor,
                effective_trainrecipesettings_lrminfactor,
                reset_trainrecipesettings_lrminfactor,
            ),
            (
                TrainRecipeCatalogRelationField::WarmupBiasLr,
                edit_trainrecipesettings_warmupbiaslr,
                effective_trainrecipesettings_warmupbiaslr,
                reset_trainrecipesettings_warmupbiaslr,
            ),
        ];
        let pristine = settings_snapshot()
            .settingsstate
            .workflows
            .train
            .request
            .recipe;
        for row in TRAIN_RECIPE_CATALOG {
            let mut defaults = pristine.clone();
            select_trainrecipesettings(&mut defaults, row.optimizer);
            for &(field, edit, effective, reset) in operations {
                let mut recipe = defaults.clone();
                edit(&mut recipe, 0.375);
                assert!(recipe.overrides.overridden(field));
                assert_eq!(effective(&recipe), 0.375);
                reset(&mut recipe);
                assert!(!recipe.overrides.overridden(field));
                assert_eq!(recipe, defaults);
            }
            let mut recipe = defaults.clone();
            edit_trainrecipesettings_lrdrop(&mut recipe, 9);
            edit_trainrecipesettings_lrscheduler(&mut recipe, TrainLrSchedulerKind::Cosine);
            edit_trainrecipesettings_nesterov(&mut recipe, true);
            assert_eq!(effective_trainrecipesettings_lrdrop(&recipe), 9);
            assert_eq!(
                effective_trainrecipesettings_lrscheduler(&recipe),
                TrainLrSchedulerKind::Cosine
            );
            assert!(effective_trainrecipesettings_nesterov(&recipe));
            reset_trainrecipesettings_lrdrop(&mut recipe);
            assert!(
                recipe
                    .overrides
                    .overridden(TrainRecipeCatalogRelationField::LrScheduler)
            );
            reset_trainrecipesettings_lrscheduler(&mut recipe);
            assert!(
                recipe
                    .overrides
                    .overridden(TrainRecipeCatalogRelationField::Nesterov)
            );
            reset_trainrecipesettings_nesterov(&mut recipe);
            assert_eq!(recipe, defaults);
            edit_trainrecipesettings_lr(&mut recipe, 0.4);
            edit_trainrecipesettings_lrdrop(&mut recipe, 9);
            reset_trainrecipesettings(&mut recipe);
            assert_eq!(recipe, defaults);
        }
    }

    #[test]
    fn recipe_projection_rejects_invalid_constraints_without_changing_the_draft() {
        use crate::application_codec::{FromApplicationValue, IntoApplicationValue, Value};
        use crate::generated::*;
        let recipe = settings_snapshot()
            .settingsstate
            .workflows
            .train
            .request
            .recipe;
        let original = recipe.clone().into_application_value();
        for fact in TRAIN_RECIPE_CATALOG_RELATION {
            let leaf = SETTINGS_LEAVES
                .iter()
                .find(|leaf| leaf.path == fact.destination_path)
                .unwrap();
            let Value::Object(fields) = &original else {
                panic!("recipe must be an object")
            };
            let (_, current) = fields
                .iter()
                .find(|(name, _)| name == fact.source_path)
                .unwrap();
            let mut invalid_values = Vec::new();
            match current {
                Value::Float(_) => {
                    invalid_values.push(Value::Float(f64::INFINITY));
                    if let Some(minimum) = leaf.minimum {
                        invalid_values.push(Value::Float(minimum - 1.0));
                    }
                    if let Some(maximum) = leaf.maximum {
                        invalid_values.push(Value::Float(maximum + 1.0));
                    }
                }
                Value::Signed(_) => invalid_values.push(Value::Signed(-1)),
                Value::Text(_) => invalid_values.push(Value::Text("unknown scheduler".into())),
                Value::Bool(_) => invalid_values.push(Value::Unsigned(2)),
                _ => panic!("unexpected recipe field shape"),
            }
            for invalid in invalid_values {
                let mut fields = fields.clone();
                fields
                    .iter_mut()
                    .find(|(name, _)| name == fact.source_path)
                    .unwrap()
                    .1 = invalid;
                assert!(
                    TrainRecipeSettings::from_application_value(Value::Object(fields)).is_err()
                );
            }
        }
        assert_eq!(recipe.into_application_value(), original);
    }

    #[test]
    fn typed_lane_replacement_coalesces_with_scalar_transaction_and_preserves_reply_order() {
        use crate::generated::*;
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let mut lanes = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .clone();
        lanes.mode = TrainLaneMode::Independent;
        lanes.models.push(TrainModelSettings {
            modelid: 1,
            seed: 42,
            coefficient: 1.0,
            recipe: snapshot
                .settingsstate
                .workflows
                .train
                .request
                .recipe
                .clone(),
        });
        lanes.nextmodelid = 2;
        model.execution_edit_locked[0] = true;
        assert!(model.replace_training_lanes(lanes.clone()).is_err());
        model.execution_edit_locked[0] = false;
        assert!(!model.has_local_edits());
        model.replace_training_lanes(lanes.clone()).unwrap();
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_workflowstrainrequestlanes(draft, 1)
            })
            .unwrap();
        lanes.mergerounds = 3;
        model.replace_training_lanes(lanes.clone()).unwrap();
        assert!(model.take_request([false, true, true]).is_none());
        let first = model.take_request([true; 3]).unwrap();
        assert_eq!(first.laneconfiguration, Some(lanes.clone()));
        assert_eq!(first.updates.len(), 1);
        lanes.mergerounds = 4;
        model.replace_training_lanes(lanes.clone()).unwrap();
        assert!(model.take_request([true; 3]).is_none());
        model.settle_success(&snapshot);
        assert_training_lanes(&model, &lanes);
        assert_eq!(
            model.take_request([true; 3]).unwrap().laneconfiguration,
            Some(lanes)
        );
        model.settle_failure(Some(&snapshot));
        assert!(!model.has_local_edits());
        assert_eq!(model.draft, Some(snapshot.settingsstate));
    }

    #[test]
    fn locked_lane_transaction_allows_ordered_independent_edits_during_pending_and_active_training()
    {
        use crate::generated::*;
        let mut snapshot = settings_snapshot();
        // CLEANUP-IGNORE: Shared installation precedes one generated field read; lock and capacity cases exercise different transactions.
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let lanes = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .clone();
        model.replace_training_lanes(lanes.clone()).unwrap();
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_workflowstrainrequestlanes(draft, 2)
            })
            .unwrap();
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_workflowstraincompileddatasetdir(draft, "/next/dataset".into())
            })
            .unwrap();
        model
            .edit(EditCadence::Immediate, |draft| edit_uidarkmode(draft, true))
            .unwrap();
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_uishowworkspaceperformance(draft, true)
            })
            .unwrap();
        // Pending training and active training both lock admission at the caller.
        let pending = model.take_request([false, true, true]).unwrap();
        assert!(pending.laneconfiguration.is_none());
        assert_eq!(
            pending.updates,
            vec![
                update_uidarkmode(true),
                update_uishowworkspaceperformance(true)
            ]
        );
        assert_eq!(model.queued_len(), 2);
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_uidarkmode(draft, false)
            })
            .unwrap();
        assert!(model.take_request([false, true, true]).is_none());
        snapshot.revision += 1;
        snapshot.settingsstate.ui.darkmode = true;
        snapshot.settingsstate.ui.showworkspaceperformance = true;
        model.settle_success(&snapshot);
        assert!(!model.draft.as_ref().unwrap().ui.darkmode);
        assert_eq!(
            model.draft.as_ref().unwrap().workflows.train.request.lanes,
            2
        );
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .compileddatasetdir,
            "/next/dataset"
        );
        let active = model.take_request([false, true, true]).unwrap();
        assert!(active.laneconfiguration.is_none());
        assert_eq!(active.updates, vec![update_uidarkmode(false)]);
        snapshot.revision += 1;
        snapshot.settingsstate.ui.darkmode = false;
        model.settle_success(&snapshot);
        assert!(model.take_request([false, true, true]).is_none());
        assert!(!model.update_in_flight());
        let settled = model.take_request([true; 3]).unwrap();
        assert_eq!(settled.laneconfiguration, Some(lanes));
        assert_eq!(
            settled.updates,
            vec![
                update_workflowstrainrequestlanes(2),
                update_workflowstraincompileddatasetdir("/next/dataset".into())
            ]
        );
        model.settle_failure(Some(&snapshot));
        assert!(!model.has_local_edits());
        assert_eq!(model.draft, Some(snapshot.settingsstate));
    }

    #[test]
    fn lane_transaction_capacity_rejects_partial_scalar_admission() {
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let lanes = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .clone();
        model.replace_training_lanes(lanes).unwrap();
        model.queued = occupied_queue(
            crate::generated::SETTINGS_UPDATE_CAPACITY,
            crate::generated::settings_access::field_ui::field_dark_mode::FIELD.id,
        );
        let prior = model.draft.clone();
        assert!(
            model
                .edit(EditCadence::Immediate, |draft| {
                    let value = !draft.ui.darkmode;
                    crate::generated::edit_uidarkmode(draft, value)
                })
                .is_err()
        );
        assert_eq!(model.draft, prior);
        let request = model.take_request([true; 3]).unwrap();
        assert!(request.laneconfiguration.is_some());
        assert_eq!(
            request.updates.len(),
            crate::generated::SETTINGS_UPDATE_CAPACITY
        );
        assert_eq!(model.queued_len(), 0);
    }

    #[test]
    fn native_count_queue_keeps_recipe_edits_atomic_and_never_synthesizes_membership() {
        use crate::generated::*;
        let mut snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        model
            .edit_recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::SGD))
            .unwrap();
        model.resize_training_models(2).unwrap();
        assert!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .laneconfiguration
                .models
                .is_empty()
        );
        model
            .edit(EditCadence::Immediate, |draft| edit_uidarkmode(draft, true))
            .unwrap();
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_workflowstrainoutputautomatic(draft, false)
            })
            .unwrap();
        let independent = model.take_request([false, true, true]).unwrap();
        assert_eq!(
            independent.updates,
            vec![
                update_uidarkmode(true),
                update_workflowstrainoutputautomatic(false)
            ]
        );
        assert!(independent.trainingmodelcount.is_none());
        snapshot.settingsstate.ui.darkmode = true;
        snapshot.settingsstate.workflows.train.output.automatic = false;
        model.settle_success(&snapshot);
        let request = model.take_request([true; 3]).unwrap();
        assert_eq!(request.trainingmodelcount, Some(2));
        assert_eq!(
            request.updates,
            vec![update_workflowstrainrequestrecipeoptimizer(
                TrainOptimizerKind::SGD
            )]
        );
        assert!(request.laneconfiguration.is_none());
        assert!(model.training_membership_pending());
        let recipe = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .recipe
            .clone();
        snapshot.settingsstate.workflows.train.request.lanes = 2;
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .models = vec![TrainModelSettings {
            modelid: 41,
            seed: 77,
            recipe,
            coefficient: 1.0,
        }];
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .nextmodelid = 42;
        model.settle_success(&snapshot);
        assert_training_lanes(
            &model,
            &snapshot
                .settingsstate
                .workflows
                .train
                .request
                .laneconfiguration,
        );
        assert!(!model.training_membership_pending());
        assert!(model.resize_training_models(0).is_err());
        assert!(
            model
                .resize_training_models(TRAINING_MODEL_CAPACITY as u32 + 1)
                .is_err()
        );
        model.execution_edit_locked = [true, true, true];
        assert!(model.resize_training_models(1).is_err());
        assert!(
            model
                .edit(EditCadence::Immediate, |draft| {
                    edit_workflowstrainrequestbatchsize(draft, 4)
                })
                .is_err()
        );
        assert!(
            model
                .edit(EditCadence::Immediate, |draft| {
                    edit_workflowstraincompileddatasetdir(draft, "/next/dataset".into())
                })
                .is_err()
        );
        model
            .edit(EditCadence::Immediate, |draft| {
                edit_uidarkmode(draft, false)
            })
            .unwrap();
        assert_eq!(
            model.take_request([false, true, true]).unwrap().updates,
            vec![update_uidarkmode(false)]
        );
    }

    #[test]
    fn interactive_preparation_locks_do_not_block_queued_submission_and_active_requests_remain_queued()
     {
        use crate::generated::*;
        let snapshot = settings_snapshot();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        let updates = model
            .edit_group(EditCadence::Debounced, |draft| {
                [
                    edit_workflowsvalidaterequestbatchsize(draft, 4),
                    edit_uidarkmode(draft, true),
                    edit_workflowspredictrequestlanes(draft, 3),
                    edit_workflowsvalidateoutputautomatic(draft, false),
                    edit_workflowstrainrequestlanes(draft, 2),
                ]
            })
            .unwrap();
        let EditSchedule::Debounce(generation) = updates else {
            panic!("debounced edits")
        };
        model.execution_edit_locked = [true; 3];
        assert!(model.debounce.expire(generation));
        assert!(
            model
                .edit(EditCadence::Debounced, |draft| {
                    edit_workflowspredictrequestlanes(draft, 4)
                })
                .is_err()
        );
        let independent = model.take_request([false; 3]).unwrap();
        assert_eq!(
            independent.updates,
            vec![
                update_uidarkmode(true),
                update_workflowsvalidateoutputautomatic(false)
            ]
        );
        assert!(model.take_request([true; 3]).is_none());
        model.settle_success(&snapshot);
        let preflight = model.take_request([true; 3]).unwrap();
        assert_eq!(
            preflight.updates,
            vec![
                update_workflowsvalidaterequestbatchsize(4),
                update_workflowspredictrequestlanes(3),
                update_workflowstrainrequestlanes(2)
            ]
        );
        assert_eq!(model.execution_edit_locked, [true; 3]);
        model.settle_failure(Some(&snapshot));
        assert!(!model.has_local_edits());
        assert_eq!(model.draft, Some(snapshot.settingsstate));
    }

    #[test]
    fn scoped_recipe_edits_keep_model_identity_and_atomic_native_growth() {
        use crate::generated::*;
        let mut snapshot = settings_snapshot();
        let global = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .recipe
            .clone();
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .models = vec![
            TrainModelSettings {
                modelid: 19,
                seed: 77,
                coefficient: 0.25,
                recipe: global.clone(),
            },
            TrainModelSettings {
                modelid: 29,
                seed: 91,
                coefficient: 0.75,
                recipe: global.clone(),
            },
        ];
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .nextmodelid = 30;
        let original = snapshot
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration
            .clone();
        let mut model = SettingsModel::default();
        model.install(&snapshot);
        model.recipe_model = Some(29);
        model
            .edit_recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::SGD))
            .unwrap();
        model
            .edit_recipe(TrainRecipeSettingsEdit::Lr(0.004))
            .unwrap();
        model
            .edit_recipe(TrainRecipeSettingsEdit::WarmupBiasLr(0.04))
            .unwrap();
        model
            .edit_recipe(TrainRecipeSettingsEdit::Clear(
                TrainRecipeCatalogRelationField::Lr,
            ))
            .unwrap();
        let changed = &model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .laneconfiguration;
        assert_eq!(changed.models[0], original.models[0]);
        assert_eq!(
            (
                changed.models[1].modelid,
                changed.models[1].seed,
                changed.models[1].coefficient
            ),
            (29, 91, 0.75)
        );
        assert_eq!(changed.nextmodelid, 30);
        assert_eq!(changed.models[1].recipe.lr, 0.01);
        assert_eq!(changed.models[1].recipe.warmupbiaslr, 0.04);
        assert_eq!(
            model.draft.as_ref().unwrap().workflows.train.request.recipe,
            global
        );
        model.edit_recipe(TrainRecipeSettingsEdit::Reset).unwrap();
        let retained = model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .laneconfiguration
            .clone();
        assert_eq!(retained.models[1].recipe.optimizer, TrainOptimizerKind::SGD);
        assert_eq!(retained.models[1].recipe.warmupbiaslr, 0.1);
        model.recipe_model = None;
        model
            .edit_recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::Muon))
            .unwrap();
        model
            .edit_recipe(TrainRecipeSettingsEdit::Lr(0.003))
            .unwrap();
        model.resize_training_models(3).unwrap();
        let request = model.take_request([true; 3]).unwrap();
        assert_eq!(request.laneconfiguration, Some(retained.clone()));
        assert_eq!(request.trainingmodelcount, Some(3));
        assert_eq!(
            request.updates,
            vec![
                update_workflowstrainrequestrecipeoptimizer(TrainOptimizerKind::Muon),
                update_workflowstrainrequestrecipelr(0.003)
            ]
        );
        assert_training_lanes(&model, &retained);
        assert!(model.edit_recipe(TrainRecipeSettingsEdit::Reset).is_err());
        model.settle_failure(Some(&snapshot));
        model.recipe_model = Some(99);
        assert!(model.edit_recipe(TrainRecipeSettingsEdit::Reset).is_err());
        assert!(!model.has_local_edits());
    }
}
