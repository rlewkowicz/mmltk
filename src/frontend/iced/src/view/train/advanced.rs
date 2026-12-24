//! Train settings read native capabilities and apply domain transactions here.
//! The site owns field placement, disclosure, copy, and option labels.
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

pub(crate) use train_settings::Action;
pub(crate) const RECIPE_OPTIONS_ID: &str = "train.recipe.options";

pub fn update(model: &mut SettingsModel, action: Action) -> Result<Option<EditSchedule>, String> {
    let cadence = EditCadence::Debounced;
    match action {
        Action::TrainShowRecipe(_) => return Ok(None),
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

pub(crate) struct Schedulers(TrainOptimizerKind);

pub(crate) struct Schedule {
    pub(crate) kind: TrainLrSchedulerKind,
    pub(crate) available: bool,
}

impl Schedulers {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Schedule> {
        native::TRAIN_LR_SCHEDULER_KIND_VALUES
            .iter()
            .map(|&kind| Schedule {
                kind,
                available: native::train_scheduler_available(self.0, kind),
            })
    }
}

pub(crate) struct RankBatch {
    pub(crate) admitted: bool,
    // Admitted counts are signed i32, while planned counts are unsigned u64.
    pub(crate) lower: i128,
    pub(crate) upper: i128,
}

impl RankBatch {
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

pub(crate) struct TrainingForm<'a> {
    pub(crate) rank: Option<RankBatch>,
    pub(crate) execution: Option<&'a native::ExecutionFacts>,
    pub(crate) validation: Option<&'a native::ExecutionFacts>,
    pub(crate) request: &'a native::TrainRequest,
    pub(crate) open: bool,
    pub(crate) editable: bool,
    pub(crate) modes: Choices<native::TrainLaneMode>,
    pub(crate) counts: Cow<'a, str>,
    pub(crate) caps: Cow<'a, str>,
    pub(crate) apply_workers: bool,
    pub(crate) local_exchange: bool,
    pub(crate) admitted: Option<&'a native::TrainingExecutionFacts>,
    pub(crate) model_id: Option<u64>,
    pub(crate) model: Option<&'a native::TrainModelSettings>,
    pub(crate) global: bool,
    pub(crate) seed: SettingsLeafConstraint,
    pub(crate) coefficient: SettingsLeafConstraint,
    pub(crate) recipe: native::TrainRecipeSettings,
    pub(crate) optimizers: &'static [native::TrainRecipeCatalogEntry],
    pub(crate) schedulers: Schedulers,
    pub(crate) balancing: Choices<native::TrainBalancing>,
    pub(crate) distributions: &'a [native::TrainingDistributionFacts],
    pub(crate) admitted_config: Option<&'a native::NativeRfDetrConfig>,
    pub(crate) stock: Option<&'static native::PresetCatalogEntry>,
    pub(crate) assignments: Choices<native::TrainAssignmentKind>,
    pub(crate) match_free: bool,
    pub(crate) denoising: bool,
    pub(crate) cadences: Choices<native::TrainMergeCadence>,
    pub(crate) rounds: SettingsLeafConstraint,
    pub(crate) policies: Choices<native::TrainFinalPolicy>,
    pub(crate) default_policy: bool,
}

impl crate::studio::Page for TrainingForm<'_> {
    const FEATURE: FeatureId = FeatureId::Train;
}

impl<'a> TrainingForm<'a> {
    fn new(
        draft: &'a native::GuiSettingsState,
        settings: &'a SettingsModel,
        enabled: bool,
        application: &'a ApplicationModel,
        open: bool,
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
            open,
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

pub fn view<'a>(
    settings: &'a SettingsModel,
    enabled: bool,
    model: &'a ApplicationModel,
    recipe_open: bool,
) -> Element<'a, Action> {
    let Some(draft) = settings.draft.as_ref() else {
        return training_unavailable::view(&training_unavailable::State::default())
            .map(|never| match never {});
    };
    let form = TrainingForm::new(draft, settings, enabled, model, recipe_open);
    let settings_input = TrainDraft::new(draft, enabled, settings.scope());
    train_settings::view(&train_settings::State::default(), &form, &settings_input)
}

#[cfg(test)]
mod tests;
