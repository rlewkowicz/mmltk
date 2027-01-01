//! Train settings read native capabilities and apply domain transactions here.
//! The site owns field placement, copy, and option labels.
use super::lanes;
use crate::fluent_theme::Element;
use crate::generated::{
    self as native, FeatureId, SettingsLeafConstraint, TrainLrSchedulerKind, TrainOptimizerKind,
    TrainingNormalization, settings_access::TrainDraft,
};
use crate::studio::{train_settings, training_basics, training_unavailable};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::Choices;
use crate::view::workflow::fields;
use crate::view_model::ApplicationModel;
use std::borrow::Cow;

/// Reuses typed training form interactions for advanced and basic settings.
pub(crate) use train_settings::Action;

/// Route training edits to scoped fields, recipes or lane transactions, returning no schedule for
/// local text and selection changes.
pub fn update(model: &mut SettingsModel, action: Action) -> Result<Option<EditSchedule>, String> {
    let cadence = EditCadence::Debounced;
    match action {
        Action::Edit(cadence, edit) => {
            model.edit_bound_fields(FeatureId::Train, cadence, vec![edit?])
        }
        Action::TrainRecipe(edit) => model.edit_recipe(edit),
        Action::TrainGlobal => {
            lanes::select(model, None)?;
            return Ok(None);
        }
        Action::TrainScope(id) => {
            lanes::select(model, Some(id))?;
            return Ok(None);
        }
        Action::TrainLanes(count) => lanes::count(model, count),
        Action::TrainCountsChanged(values) => {
            model.edit_worker_text(true, values)?;
            return Ok(None);
        }
        Action::TrainCapsChanged(values) => {
            model.edit_worker_text(false, values)?;
            return Ok(None);
        }
        Action::TrainApplyWorkers => lanes::apply_workers(model),
        Action::TrainAlternate(selected) => model.edit(cadence, |draft| {
            native::edit_workflowstrainrequestnormalization(
                draft,
                if selected {
                    TrainingNormalization::AlternateCardGlobal
                } else {
                    TrainingNormalization::Global
                },
            )
        }),
        Action::TrainBalance(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainrequestdatapolicybalancing(draft, value)
        }),
        Action::TrainAssign(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainrequesttrainingsupervisionassignment(draft, value)
        }),
        Action::TrainDenoise(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainrequesttrainingsupervisiondenoisingenabled(draft, value)
        }),
        Action::TrainMode(mode) => lanes::configure(model, |config| {
            config.mode = mode;
            Ok(())
        }),
        Action::TrainCadence(cadence) => lanes::configure(model, |config| {
            config.mergecadence = cadence;
            Ok(())
        }),
        Action::TrainMergeRounds(rounds) => lanes::configure(model, |config| {
            config.mergerounds = rounds;
            Ok(())
        }),
        Action::TrainDefaultPolicy => lanes::configure(model, |config| {
            config.finalpolicy = None;
            Ok(())
        }),
        Action::TrainFinalPolicy(policy) => lanes::configure(model, |config| {
            config.finalpolicy = Some(policy);
            Ok(())
        }),
        Action::TrainSeedChanged(seed) => lanes::edit_model(model, |entry| entry.seed = seed),
        Action::TrainCoefficientChanged(value) => {
            lanes::edit_model(model, |entry| entry.coefficient = value)
        }
    }
    .map(Some)
}

/// Resolves scheduler availability for one optimizer.
pub(crate) struct Schedulers(
    /// Optimizer whose native capability relation controls the schedule choices.
    TrainOptimizerKind,
);

/// Presents one scheduler with its compatibility flag.
pub(crate) struct Schedule {
    /// Native learning rate schedule represented by this choice.
    pub(crate) kind: TrainLrSchedulerKind,
    /// Whether the selected optimizer supports this scheduler.
    pub(crate) available: bool,
}

impl Schedulers {
    /// Yield all generated schedulers with compatibility evaluated for the active optimizer.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Schedule> {
        native::TRAIN_LR_SCHEDULER_KIND_VALUES
            .iter()
            .map(|&kind| Schedule {
                kind,
                available: native::train_scheduler_available(self.0, kind),
            })
    }
}

/// Reports the range of image counts assigned per training rank.
pub(crate) struct RankBatch {
    /// Whether the range comes from admitted workers instead of a plan.
    pub(crate) admitted: bool,
    /// Minimum images per rank, widened to hold signed admitted or unsigned planned counts.
    pub(crate) lower: i128,
    /// Maximum images per rank in the same lossless integer representation.
    pub(crate) upper: i128,
}

impl RankBatch {
    /// Prefer admitted rank counts, returning no range for an empty admitted list and consulting
    /// plans only without admission.
    fn current(
        admitted: Option<&native::TrainingExecutionFacts>,
        planned: Option<&native::TrainingBatchDistribution>,
    ) -> Option<Self> {
        if let Some(facts) = admitted {
            let mut ranks = facts.rankbatches.iter().copied();
            let first = ranks.next()?;
            let (lower, upper) = ranks.fold((first, first), |(low, high), count| {
                (low.min(count), high.max(count))
            });
            return Some(Self {
                admitted: true,
                lower: lower.into(),
                upper: upper.into(),
            });
        }
        planned.map(|facts| Self {
            admitted: false,
            lower: facts.minimumrankbatch.into(),
            upper: facts.maximumrankbatch.into(),
        })
    }
}

/// Combines the recipe being edited with runtime facts and supported training controls.
pub(crate) struct TrainingForm<'a> {
    /// Optional batch range for the admitted or planned ranks.
    pub(crate) rank: Option<RankBatch>,
    /// Matching execution facts for training when available.
    pub(crate) execution: Option<&'a native::ExecutionFacts>,
    /// Matching execution facts for validation during training.
    pub(crate) validation: Option<&'a native::ExecutionFacts>,
    /// Draft training request borrowed by the form.
    pub(crate) request: &'a native::TrainRequest,
    /// Whether changes are allowed and model membership is settled.
    pub(crate) editable: bool,
    /// Lane execution modes with the configured mode selected.
    pub(crate) modes: Choices<native::TrainLaneMode>,
    /// Unsubmitted worker count text or formatted installed rank batches.
    pub(crate) counts: Cow<'a, str>,
    /// Unsubmitted worker cap text or formatted installed limits.
    pub(crate) caps: Cow<'a, str>,
    /// Whether the paired worker allocation fields may be submitted.
    pub(crate) apply_workers: bool,
    /// Whether transport and worker membership support local exchange.
    pub(crate) local_exchange: bool,
    /// Training placement facts for the current admitted configuration.
    pub(crate) admitted: Option<&'a native::TrainingExecutionFacts>,
    /// Optional model identity selected for recipe editing.
    pub(crate) model_id: Option<u64>,
    /// Matching model entry when the selected ID is still available.
    pub(crate) model: Option<&'a native::TrainModelSettings>,
    /// Whether the shared recipe scope action is offered.
    pub(crate) global: bool,
    /// Native constraints for the selected model's seed.
    pub(crate) seed: SettingsLeafConstraint,
    /// Native constraints for the model's merge coefficient.
    pub(crate) coefficient: SettingsLeafConstraint,
    /// Resolved copy of the selected model or shared optimizer recipe.
    pub(crate) recipe: native::TrainRecipeSettings,
    /// Generated catalog supplying optimizer choices and recipe defaults.
    pub(crate) optimizers: &'static [native::TrainRecipeCatalogEntry],
    /// Schedule choices checked against the recipe optimizer.
    pub(crate) schedulers: Schedulers,
    /// Data balancing choices marked with the draft policy.
    pub(crate) balancing: Choices<native::TrainBalancing>,
    /// Reported training distributions or an empty slice without training data.
    pub(crate) distributions: &'a [native::TrainingDistributionFacts],
    /// Training configuration from the prepared model when selection matches.
    pub(crate) admitted_config: Option<&'a native::NativeRfDetrConfig>,
    /// First catalog preset matching the prepared or canonical task.
    pub(crate) stock: Option<&'static native::PresetCatalogEntry>,
    /// Supervision assignment choices for the current training request.
    pub(crate) assignments: Choices<native::TrainAssignmentKind>,
    /// Whether model capabilities advertise match-free assignment.
    pub(crate) match_free: bool,
    /// Whether model capabilities advertise denoising supervision.
    pub(crate) denoising: bool,
    /// Available merge cadences and configured selection.
    pub(crate) cadences: Choices<native::TrainMergeCadence>,
    /// Limits for the number of merge rounds.
    pub(crate) rounds: SettingsLeafConstraint,
    /// Final output policies with the effective native choice marked.
    pub(crate) policies: Choices<native::TrainFinalPolicy>,
    /// Whether the explicit final policy can be cleared.
    pub(crate) default_policy: bool,
}

impl crate::studio::Page for TrainingForm<'_> {
    /// Use Train bindings for the advanced form.
    const FEATURE: FeatureId = FeatureId::Train;
}

impl<'a> TrainingForm<'a> {
    /// Resolve recipe defaults on a copy, preserving model selection and overrides while
    /// incorporating matching runtime capabilities.
    fn new(
        draft: &'a native::GuiSettingsState,
        settings: &'a SettingsModel,
        enabled: bool,
        application: &'a ApplicationModel,
    ) -> Self {
        let train = &draft.workflows.train;
        let request = &train.request;
        let configuration = &request.laneconfiguration;
        let model = configuration
            .models
            .iter()
            .find(|entry| Some(entry.modelid) == settings.recipe_model);
        let mut recipe = model.map_or(&request.recipe, |entry| &entry.recipe).clone();
        // Re-resolve catalog defaults without changing the selected model or
        // its override bits. The catalog relation supplies every recipe value.
        let optimizer = recipe.optimizer;
        native::select_trainrecipesettings(&mut recipe, optimizer);

        let prepared = application
            .model_snapshot
            .as_ref()
            .filter(|_| application.model_selection_matches(draft, FeatureId::Train))
            .map(|snapshot| &snapshot.selection);
        let canonical = (train.modelsource == native::ModelSelectionSource::Canonical)
            .then(|| {
                native::RFDETR_PRESET_CATALOG
                    .iter()
                    .find(|preset| preset.presetname.as_ref() == request.presetname)
            })
            .flatten();
        let stock_task = prepared
            .map(|selection| selection.task)
            .or_else(|| canonical.map(|preset| preset.task));
        let capabilities = prepared
            .map(|selection| &selection.trainingcapabilities)
            .or_else(|| canonical.map(|preset| &preset.trainingcapabilities));
        let editable = enabled && !settings.training_membership_pending();
        let admitted = fields::admitted_training(application, settings);
        let execution = fields::execution_facts(FeatureId::Train, false, application, settings);
        let planned = execution
            .and(application.settings_snapshot.as_ref())
            .map(|snapshot| &snapshot.trainingbatchdistribution);
        Self {
            request,
            rank: RankBatch::current(admitted, planned),
            execution,
            validation: fields::execution_facts(FeatureId::Train, true, application, settings),
            editable,
            modes: Choices::new(native::TRAIN_LANE_MODE_VALUES, Some(configuration.mode)),
            counts: lanes::worker_text(settings.worker_counts.as_deref(), &request.rankbatches),
            caps: lanes::worker_text(settings.worker_caps.as_deref(), &request.rankcaps),
            apply_workers: editable,
            local_exchange: native::training_local_exchange(
                request.transport,
                !request.workerdevices.is_empty(),
            ),
            admitted,
            model_id: settings.recipe_model,
            model,
            global: true,
            seed: native::constraint_trainmodelsettingsseed(),
            coefficient: native::constraint_trainmodelsettingscoefficient(),
            recipe,
            optimizers: native::TRAIN_RECIPE_CATALOG,
            schedulers: Schedulers(optimizer),
            balancing: Choices::new(
                native::TRAIN_BALANCING_VALUES,
                Some(request.datapolicy.balancing),
            ),
            distributions: application
                .workflow
                .training
                .as_ref()
                .map_or(&[], |run| run.sources.distributions.as_slice()),
            admitted_config: prepared.and_then(|selection| selection.trainingconfig.as_ref()),
            stock: native::RFDETR_PRESET_CATALOG
                .iter()
                .find(|preset| Some(preset.task) == stock_task),
            assignments: Choices::new(
                native::TRAIN_ASSIGNMENT_KIND_VALUES,
                Some(request.trainingsupervision.assignment),
            ),
            match_free: capabilities.is_some_and(|value| value.matchfree),
            denoising: capabilities.is_some_and(|value| value.denoising),
            cadences: Choices::new(
                native::TRAIN_MERGE_CADENCE_VALUES,
                Some(configuration.mergecadence),
            ),
            rounds: native::constraint_trainlaneconfigurationmergerounds(),
            policies: Choices::new(
                native::TRAIN_FINAL_POLICY_VALUES,
                Some(native::effective_train_final_policy(configuration)),
            ),
            default_policy: editable,
        }
    }
}

/// Render scoped basic training fields when a settings draft exists.
pub fn basics(settings: &SettingsModel, enabled: bool) -> Option<Element<'_, Action>> {
    let draft = TrainDraft::new(settings.draft.as_ref()?, enabled, settings.scope());
    Some(
        training_basics::view(&training_basics::State::default(), &draft).map(
            |input| match input {
                training_basics::Action::Edit(cadence, edit) => Action::Edit(cadence, edit),
            },
        ),
    )
}

/// Render advanced training options or the unavailable state before settings installation.
pub fn view<'a>(
    settings: &'a SettingsModel,
    enabled: bool,
    model: &'a ApplicationModel,
) -> Element<'a, Action> {
    let Some(draft) = settings.draft.as_ref() else {
        return training_unavailable::view(&training_unavailable::State::default())
            .map(|never| match never {});
    };
    let form = TrainingForm::new(draft, settings, enabled, model);
    let settings_input = TrainDraft::new(draft, enabled, settings.scope());
    train_settings::view(&train_settings::State::default(), &form, &settings_input)
}

#[cfg(test)]
mod tests;
