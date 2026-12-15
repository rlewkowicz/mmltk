use crate::fluent_theme::Element;
use crate::generated::{TrainLrSchedulerKind, TrainOptimizerKind, TrainRecipeSettingsEdit};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::{CardHeading, card_section, controls, disclosure};
use crate::view::workflow::fields;
use iced::widget::{column, text};

mod augmentation;
mod supervision;

const DIVIDER_SPACING: f32 = 10.0;

#[derive(Debug, Clone)]
pub enum Message {
    RecipeOptions,
    Lanes(super::lanes::Message),
    BatchSize(u64),
    ValidationBatchSize(u64),
    Epochs(i32),
    GradientAccumulation(i32),
    Recipe(TrainRecipeSettingsEdit),
    Ema(bool),
    Augmentation(bool),
    AugmentationScalar(augmentation::ScalarEdit, f32),
    PerceptualDownscale(bool),
    FreezeEncoder(bool),
    UnfreezeLast(i32),
    DisableAugmentationLast(i32),
    Supervision(supervision::Message),
}

#[cfg(test)]
fn recipe(optimizer: TrainOptimizerKind) -> &'static crate::generated::TrainRecipeCatalogEntry {
    crate::generated::TRAIN_RECIPE_CATALOG
        .iter()
        .find(|recipe| recipe.optimizer == optimizer)
        .unwrap_or_else(|| &crate::generated::TRAIN_RECIPE_CATALOG[0])
}

#[cfg(test)]
fn effective_scheduler(request: &crate::generated::TrainRequest) -> TrainLrSchedulerKind {
    crate::generated::effective_trainrecipesettings_lrscheduler(&request.recipe)
}

const fn optimizer_label(optimizer: TrainOptimizerKind) -> &'static str {
    match optimizer {
        TrainOptimizerKind::AdamW => "AdamW",
        TrainOptimizerKind::Muon => "Muon",
        TrainOptimizerKind::SGD => "SGD",
    }
}

const fn scheduler_label(scheduler: TrainLrSchedulerKind) -> &'static str {
    match scheduler {
        TrainLrSchedulerKind::Step => "Step",
        TrainLrSchedulerKind::Cosine => "Cosine",
        TrainLrSchedulerKind::UltralyticsLinear => "Ultralytics linear",
    }
}

pub fn update(model: &mut SettingsModel, message: Message) -> Result<Option<EditSchedule>, String> {
    let cadence = EditCadence::Debounced;
    match message {
        Message::RecipeOptions => return Ok(None),
        Message::Lanes(message) => return super::lanes::update(model, message),
        Message::BatchSize(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestbatchsize(draft, value)
        }),
        Message::ValidationBatchSize(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestvalbatchsize(draft, value)
        }),
        Message::Epochs(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestepochs(draft, value)
        }),
        Message::GradientAccumulation(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestgradaccumsteps(draft, value)
        }),
        Message::Recipe(edit) => model.edit_recipe(edit),
        Message::Augmentation(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestgpuaugmentationenabled(draft, value)
        }),
        Message::AugmentationScalar(edit, value) => model.edit(cadence, |draft| edit(draft, value)),
        Message::PerceptualDownscale(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestgpuaugmentationperceptualdownscale(
                draft, value,
            )
        }),
        Message::Ema(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestuseema(draft, value)
        }),
        Message::FreezeEncoder(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestfreezeencoder(draft, value)
        }),
        Message::UnfreezeLast(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestunfreezeencoderlastepochs(draft, value)
        }),
        Message::DisableAugmentationLast(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestdisableaugmentationlastepochs(draft, value)
        }),
        Message::Supervision(message) => supervision::update(model, message),
    }
    .map(Some)
}

fn card<'a>(content: impl Into<Element<'a, Message>>) -> Element<'a, Message> {
    crate::view::shared::card("Training settings", "", content)
}

pub(crate) const RECIPE_OPTIONS_ID: &str = "train.recipe.options";

pub fn view<'a>(
    train: Option<&'a crate::generated::TrainViewState>,
    settings: &'a SettingsModel,
    enabled: bool,
    model: &crate::view_model::ApplicationModel,
    recipe_open: bool,
) -> Element<'a, Message> {
    let Some(train) = train else {
        return card(text("Training settings unavailable"));
    };
    let request = &train.request;
    let prepared = settings
        .draft
        .as_ref()
        .filter(|draft| model.model_selection_matches(draft, crate::generated::FeatureId::Train))
        .and(model.model_snapshot.as_ref())
        .map(|value| &value.selection);
    let mut losses = column![].spacing(4);
    if let Some(config) = prepared.and_then(|selection| selection.trainingconfig.as_ref()) {
        losses = losses
            .push(text("Admitted artifact coefficients").size(12))
            .push(text(format!(
                "Classification {} · Box L1 {} · GIoU {}",
                config.clslosscoef, config.bboxlosscoef, config.gioulosscoef
            )));
        match config.task {
            crate::generated::ModelTask::Detection => {}
            crate::generated::ModelTask::Segmentation => {
                losses = losses.push(text(format!(
                    "Mask CE {} · Dice {}",
                    config.maskcelosscoef, config.maskdicelosscoef
                )));
            }
            crate::generated::ModelTask::Keypoints => {
                losses = losses.push(text(format!(
                    "Joint L1 {} · Findability {} · Visibility {} · NLL {}",
                    config.keypointl1losscoef,
                    config.keypointfindablelosscoef,
                    config.keypointvisiblelosscoef,
                    config.keypointnlllosscoef
                )));
            }
        }
    }
    let stock_task = prepared.map(|selection| selection.task).or_else(|| {
        (train.modelsource == crate::generated::ModelSelectionSource::Canonical)
            .then(|| {
                crate::generated::RFDETR_PRESET_CATALOG
                    .iter()
                    .find(|preset| preset.presetname.as_ref() == request.presetname)
                    .map(|preset| preset.task)
            })
            .flatten()
    });
    if let Some(preset) = crate::generated::RFDETR_PRESET_CATALOG
        .iter()
        .find(|preset| Some(preset.task) == stock_task)
    {
        losses = losses.push(text("Fresh training uses stock task coefficients; Resume retains the saved run configuration.").size(12));
        losses = losses.push(text(format!(
            "Classification {} · Box L1 {} · GIoU {}",
            preset.classificationlosscoefficient,
            preset.boundingboxlosscoefficient,
            preset.generalizedioulosscoefficient
        )));
        match preset.task {
            crate::generated::ModelTask::Detection => {}
            crate::generated::ModelTask::Segmentation => {
                losses = losses.push(text(format!(
                    "Mask CE {} · Dice {}",
                    preset.maskcrossentropylosscoefficient, preset.maskdicelosscoefficient
                )));
            }
            crate::generated::ModelTask::Keypoints => {
                losses = losses.push(text(format!("Joint L1 {} · Findability {} · Visibility {} · NLL {}", preset.keypointl1losscoefficient, preset.keypointfindablelosscoefficient, preset.keypointvisiblelosscoefficient, preset.keypointnlllosscoefficient))).push(text("Joint names, connections, flip pairs, and OKS sigmas come from the admitted dataset schema.").size(12));
            }
        }
    }

    let scoped_recipe = settings
        .recipe_model
        .and_then(|id| {
            request
                .laneconfiguration
                .models
                .iter()
                .find(|entry| entry.modelid == id)
        })
        .map_or(&request.recipe, |entry| &entry.recipe);
    let enabled = enabled && !settings.training_membership_pending();
    let lr = crate::generated::effective_trainrecipesettings_lr(scoped_recipe);
    let lr_encoder = crate::generated::effective_trainrecipesettings_lrencoder(scoped_recipe);
    let scheduler = crate::generated::effective_trainrecipesettings_lrscheduler(scoped_recipe);
    let weight_decay = crate::generated::effective_trainrecipesettings_weightdecay(scoped_recipe);
    let momentum = crate::generated::effective_trainrecipesettings_momentum(scoped_recipe);
    let optimizer_choices = controls::grid(110.0, 3).extend(
        crate::generated::TRAIN_RECIPE_CATALOG.iter().map(|recipe| {
            controls::selected_cell(
                format!("train.recipe.optimizer.{:?}", recipe.optimizer),
                optimizer_label(recipe.optimizer),
                scoped_recipe.optimizer == recipe.optimizer,
                enabled.then_some(Message::Recipe(TrainRecipeSettingsEdit::Optimizer(
                    recipe.optimizer,
                ))),
            )
            .into()
        }),
    );
    let scheduler_choices = controls::grid(130.0, 4).extend(
        crate::generated::TRAIN_LR_SCHEDULER_KIND_VALUES
            .iter()
            .copied()
            .map(|choice| {
                controls::selected_cell(
                    format!("train.recipe.scheduler.{choice:?}"),
                    scheduler_label(choice),
                    scheduler == choice,
                    (enabled
                        && crate::generated::train_scheduler_available(
                            scoped_recipe.optimizer,
                            choice,
                        ))
                    .then_some(Message::Recipe(
                        TrainRecipeSettingsEdit::LrScheduler(choice),
                    )),
                )
                .into()
            }),
    );
    let divider = || crate::view::shared::card_section_divider().padding([DIVIDER_SPACING, 0.0]);
    let current = model.current_native_operation(crate::generated::FeatureId::Train);
    let admitted = current.and_then(|operation| {
        let facts = model.workflow.training.as_ref()?.sources.execution.as_ref()?;
        (operation.active && facts.training.operationgeneration == operation.generationfrontier)
            .then_some(facts.workerplan.as_slice())
    });
    let mut distribution = column![].spacing(6);
    if let Some(training) = &model.workflow.training {
        for facts in &training.sources.distributions {
            distribution = distribution.push(text(format!(
                "Model {} · epoch {} · {} unique images · {} scheduled draws · {} class support · {} class exposure · {} missing classes · {} unused tail",
                facts.modelid, facts.epoch + 1, facts.uniqueimages, facts.scheduleddraws,
                facts.uniqueclasssupport, facts.repeatedclassexposure, facts.missingclasses, facts.unusedtail,
            )).size(12));
        }
    }
    card(
        column![
            card_section("Training batches and lanes", CardHeading::H2, column![
            super::lanes::execution(request, settings, enabled, admitted).map(Message::Lanes),
            crate::view::shared::identified(super::TRAINING_FIELDS_ID, controls::grid(124.0, 7)
                .push(fields::number_u64(
                    "Global batch (all GPUs)",
                    request.batchsize,
                    crate::generated::constraint_workflowstrainrequestbatchsize(),
                    enabled,
                    Message::BatchSize,
                ))
                .push(fields::rank_batch(model, settings))
                .push(fields::number_i32(
                    "Gradient accumulation",
                    request.gradaccumsteps,
                    crate::generated::constraint_workflowstrainrequestgradaccumsteps(),
                    enabled,
                    Message::GradientAccumulation,
                ))
                .push(fields::effective_batch(crate::generated::FeatureId::Train, false, model, settings))
                .push(fields::number_i32("Training lanes", request.lanes, crate::generated::constraint_workflowstrainrequestlanes(), enabled, |value| Message::Lanes(super::lanes::Message::Count(value))))
                .push(fields::number_i32(
                    "Epochs",
                    request.epochs,
                    crate::generated::constraint_workflowstrainrequestepochs(),
                    enabled,
                    Message::Epochs,
                ))
                .push(fields::read_only("Images / session round", "train.aggregate_batch", fields::execution_facts(crate::generated::FeatureId::Train, false, model, settings).map_or_else(|| "Updating".into(), |facts| facts.aggregateroundimages.to_string())))),
            text("Global batch is split across the selected GPUs for each microbatch. Every model uses all selected GPUs; lanes do not select GPUs.").size(12),
            text(if request.laneconfiguration.mode == crate::generated::TrainLaneMode::SharedGradients {
                "One model: effective batch per update = global batch × training lanes × gradient accumulation."
            } else {
                "One model per lane: effective batch per model update = global batch × gradient accumulation. A session round includes every model."
            }).size(12),
            ].spacing(crate::view::workflow::FIELD_SPACING)),
            divider(),
            card_section("Validation during training", CardHeading::H2, column![
            fields::numeric_grid()
                .push(fields::number_u64(
                    "Batch / validation lane",
                    request.valbatchsize,
                    crate::generated::constraint_workflowstrainrequestvalbatchsize(),
                    enabled,
                    Message::ValidationBatchSize,
                ))
                .push(fields::number_i32("Validation lanes", request.validationlanes, crate::generated::constraint_workflowstrainrequestvalidationlanes(), enabled, |value| Message::Lanes(super::lanes::Message::ValidationCount(value))))
                .push(fields::effective_batch(crate::generated::FeatureId::Train, true, model, settings))
                ,
            text("Validation runs on the primary training GPU. A batch of 0 uses the global training batch size.").size(12),
            ].spacing(crate::view::workflow::FIELD_SPACING)),
            divider(),
            controls::disclosure_button(RECIPE_OPTIONS_ID, "Model recipe and optimizer",
                recipe_open, Message::RecipeOptions).width(iced::Fill),
            disclosure("train.recipe.fields", recipe_open, column![card_section("Optimizer settings", CardHeading::H2, column![
            super::lanes::recipe_scope(request, settings, enabled).map(Message::Lanes),
            card_section(if settings.recipe_model.is_some() { "Model optimizer" } else { "Global optimizer defaults" }, CardHeading::H3, column![
            optimizer_choices,
            fields::numeric_grid()
                .push(fields::number_f64(
                    "Decoder learning rate",
                    lr,
                    crate::generated::constraint_workflowstrainrequestrecipelr(),
                    enabled,
                    |value| Message::Recipe(TrainRecipeSettingsEdit::Lr(value)),
                ))
                .push(fields::number_f64(
                    "Encoder learning rate",
                    lr_encoder,
                    crate::generated::constraint_workflowstrainrequestrecipelrencoder(),
                    enabled,
                    |value| Message::Recipe(TrainRecipeSettingsEdit::LrEncoder(value)),
                ))
                .push(fields::number_f64(
                    "Weight decay",
                    weight_decay,
                    crate::generated::constraint_workflowstrainrequestrecipeweightdecay(),
                    enabled,
                    |value| Message::Recipe(TrainRecipeSettingsEdit::WeightDecay(value)),
                ))
                .push(fields::number_f64(
                    "Momentum",
                    momentum,
                    crate::generated::constraint_workflowstrainrequestrecipemomentum(),
                    enabled,
                    |value| Message::Recipe(TrainRecipeSettingsEdit::Momentum(value)),
                )),
            controls::toggle_cell("Nesterov momentum", crate::generated::effective_trainrecipesettings_nesterov(scoped_recipe), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::Nesterov(value))).id("train.recipe.nesterov"),
            controls::action_cell("Use optimizer defaults", enabled.then_some(Message::Recipe(TrainRecipeSettingsEdit::Reset))).id("train.recipe.reset"),
            ].spacing(crate::view::workflow::FIELD_SPACING)),
            ].spacing(2.0 * crate::view::workflow::FIELD_SPACING)),
            divider(),
            card_section("Learning-rate schedule", CardHeading::H2, column![
            scheduler_choices,
            fields::numeric_grid()
                .push(fields::number_f64("Component LR factor", crate::generated::effective_trainrecipesettings_lrcomponentdecay(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipelrcomponentdecay(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::LrComponentDecay(value))))
                .push(fields::number_f64("Encoder layer LR factor", crate::generated::effective_trainrecipesettings_encoderlayerdecay(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipeencoderlayerdecay(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::EncoderLayerDecay(value))))
                .push(fields::number_f64("Warmup epochs", crate::generated::effective_trainrecipesettings_warmupepochs(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipewarmupepochs(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::WarmupEpochs(value))))
                .push(fields::number_f64("Warmup momentum", crate::generated::effective_trainrecipesettings_warmupmomentum(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipewarmupmomentum(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::WarmupMomentum(value))))
                .push(fields::number_f64("Minimum LR factor", crate::generated::effective_trainrecipesettings_lrminfactor(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipelrminfactor(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::LrMinFactor(value))))
                .push(fields::number_i32("LR drop epoch", crate::generated::effective_trainrecipesettings_lrdrop(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipelrdrop(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::LrDrop(value))))
                .push(fields::number_f64("Bias warmup LR", crate::generated::effective_trainrecipesettings_warmupbiaslr(scoped_recipe), crate::generated::constraint_workflowstrainrequestrecipewarmupbiaslr(), enabled, |value| Message::Recipe(TrainRecipeSettingsEdit::WarmupBiasLr(value)))),
            ].spacing(crate::view::workflow::FIELD_SPACING))]),
            divider(),
            card_section("Precision and encoder", CardHeading::H2, controls::grid(210.0, 3)
            .push(controls::toggle_cell(
                "Exponential moving average",
                request.useema,
                enabled,
                Message::Ema
            ).id("train.ema"))
            .push(controls::toggle_cell(
                "Freeze encoder",
                request.freezeencoder,
                enabled,
                Message::FreezeEncoder,
            ).id(crate::generated::constraint_workflowstrainrequestfreezeencoder().stable_field_id.to_string()))
            .push(fields::number_i32("Unfreeze encoder: final epochs", request.unfreezeencoderlastepochs, crate::generated::constraint_workflowstrainrequestunfreezeencoderlastepochs(), enabled, Message::UnfreezeLast))),
            divider(),
            card_section("Data sampling and augmentation", CardHeading::H2, column![
            super::lanes::balancing(request, enabled).map(Message::Lanes),
            distribution,
            controls::grid(210.0, 3)
                .push(controls::toggle_cell("GPU augmentation", request.gpuaugmentation.enabled, enabled, Message::Augmentation)
                    .id(crate::generated::constraint_workflowstrainrequestgpuaugmentationenabled().stable_field_id.to_string()))
                .push(fields::number_i32("Disable augmentation: final epochs", request.disableaugmentationlastepochs, crate::generated::constraint_workflowstrainrequestdisableaugmentationlastepochs(), enabled, Message::DisableAugmentationLast))
                .push(controls::toggle_cell("Perceptual augmentation downscaling", request.gpuaugmentation.perceptualdownscale, enabled, Message::PerceptualDownscale)
                    .id(crate::generated::constraint_workflowstrainrequestgpuaugmentationperceptualdownscale().stable_field_id.to_string())),
            augmentation::view(&request.gpuaugmentation, enabled),
            ].spacing(crate::view::workflow::FIELD_SPACING)),
            divider(),
            card_section("Task loss weights", CardHeading::H2, losses),
            divider(),
            supervision::view(train, enabled, prepared.map(|selection| &selection.trainingcapabilities)).map(Message::Supervision),
            divider(),
            super::lanes::merging(request, enabled).map(Message::Lanes),
        ]
        .spacing(0),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::TrainRecipeCatalogRelationField;
    use crate::view::settings::installed_settings_model;

    #[test]
    fn ema_uses_the_catalog_default_and_round_trips_edits() {
        let mut model = installed_settings_model();
        assert_eq!(
            model.draft.as_ref().unwrap().workflows.train.request.useema,
            crate::generated::RFDETR_PRESET_CATALOG[0]
                .trainingdefaults
                .useema,
        );
        for enabled in [true, false] {
            update(&mut model, Message::Ema(enabled)).unwrap();
            assert_eq!(
                model.draft.as_ref().unwrap().workflows.train.request.useema,
                enabled
            );
        }
    }

    #[test]
    fn augmentation_and_perceptual_edits_are_independent() {
        let mut model = installed_settings_model();
        // CLEANUP-IGNORE: Repeated typed field access checks distinct augmentation settings.
        assert!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .gpuaugmentation
                .enabled
        );
        assert!(
            !model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .gpuaugmentation
                .perceptualdownscale
        );
        update(&mut model, Message::Augmentation(false)).unwrap();
        update(&mut model, Message::PerceptualDownscale(true)).unwrap();
        let config = &model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .gpuaugmentation;
        assert!(!config.enabled);
        assert!(config.perceptualdownscale);
        update(&mut model, Message::Augmentation(true)).unwrap();
        assert!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .gpuaugmentation
                .perceptualdownscale
        );
    }

    #[test]
    fn augmentation_scalars_share_start_capture_coalescing_and_execution_lock() {
        use crate::generated::{
            FeatureId, edit_workflowstrainrequestgpuaugmentationcopypasteprobability,
        };
        use crate::view_model::StartInputs;

        let mut model = installed_settings_model();
        let captured =
            StartInputs::capture(model.draft.as_ref().unwrap(), FeatureId::Train).unwrap();
        let edit = edit_workflowstrainrequestgpuaugmentationcopypasteprobability;
        for value in [0.0, 0.1234] {
            update(&mut model, Message::AugmentationScalar(edit, value)).unwrap();
        }
        assert!(!captured.matches(model.draft.as_ref().unwrap()));
        update(&mut model, Message::Augmentation(false)).unwrap();
        update(&mut model, Message::Augmentation(true)).unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(request.gpuaugmentation.copypasteprobability, 0.1234);
        let edits = model.take_request([true; 3]).unwrap();
        assert_eq!(edits.updates.len(), 2);
        assert_eq!(
            edits.updates[0],
            crate::generated::update_workflowstrainrequestgpuaugmentationcopypasteprobability(
                0.1234
            )
        );
        let before = model.draft.clone();
        model.execution_edit_locked[0] = true;
        assert!(update(&mut model, Message::AugmentationScalar(edit, 1.0)).is_err());
        assert_eq!(model.draft, before);
    }

    #[test]
    fn captured_start_detects_independent_resampling_edits() {
        use crate::generated::FeatureId;
        use crate::view_model::StartInputs;
        let mut model = installed_settings_model();
        let captured =
            StartInputs::capture(model.draft.as_ref().unwrap(), FeatureId::Train).unwrap();
        assert!(captured.matches(model.draft.as_ref().unwrap()));
        update(&mut model, Message::PerceptualDownscale(true)).unwrap();
        assert!(!captured.matches(model.draft.as_ref().unwrap()));
        update(&mut model, Message::PerceptualDownscale(false)).unwrap();
        assert!(captured.matches(model.draft.as_ref().unwrap()));
        crate::view::train::dataset::update(
            &mut model,
            crate::view::train::dataset::Message::ResizeMethodChanged(
                crate::generated::RgbResizeMethod::Native,
                true,
            ),
        )
        .unwrap();
        assert!(!captured.matches(model.draft.as_ref().unwrap()));
        let StartInputs::Train(original) = captured else {
            panic!("train capture expected");
        };
        assert!(!original.compileperceptualdownscale);
        assert!(!original.request.gpuaugmentation.perceptualdownscale);
        assert!(original.request.gpuaugmentation.enabled);
    }

    #[test]
    fn recipe_edits_pin_values_and_reset_clears_the_basic_override_set() {
        let mut model = installed_settings_model();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Lr(0.002)),
        )
        .unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(request.recipe.lr, 0.002);
        assert!(
            request
                .recipe
                .overrides
                .overridden(TrainRecipeCatalogRelationField::Lr)
        );

        update(&mut model, Message::Recipe(TrainRecipeSettingsEdit::Reset)).unwrap();
        let overrides = &model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .recipe
            .overrides;
        assert!(!overrides.overridden(TrainRecipeCatalogRelationField::Lr));
        assert!(!overrides.overridden(TrainRecipeCatalogRelationField::LrEncoder));
        assert!(!overrides.overridden(TrainRecipeCatalogRelationField::LrScheduler));
        assert!(!overrides.overridden(TrainRecipeCatalogRelationField::WeightDecay));
        assert!(!overrides.overridden(TrainRecipeCatalogRelationField::Momentum));
    }

    #[test]
    fn scheduler_selection_tracks_optimizer_recipe_until_explicitly_overridden() {
        let mut model = installed_settings_model();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::Muon)),
        )
        .unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(
            effective_scheduler(request),
            recipe(TrainOptimizerKind::Muon).lrscheduler
        );

        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::LrScheduler(
                TrainLrSchedulerKind::Cosine,
            )),
        )
        .unwrap();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Optimizer(
                TrainOptimizerKind::AdamW,
            )),
        )
        .unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert!(
            request
                .recipe
                .overrides
                .overridden(TrainRecipeCatalogRelationField::LrScheduler)
        );
        assert_eq!(effective_scheduler(request), TrainLrSchedulerKind::Cosine);
    }

    #[test]
    fn advanced_choice_sources_are_the_generated_recipe_and_enum_inventories() {
        for recipe in crate::generated::TRAIN_RECIPE_CATALOG {
            assert!(!optimizer_label(recipe.optimizer).is_empty());
        }
        for scheduler in crate::generated::TRAIN_LR_SCHEDULER_KIND_VALUES {
            assert!(!scheduler_label(*scheduler).is_empty());
        }
    }
    #[test]
    fn model_recipe_scope_preserves_mixed_optimizers_and_resets_only_its_overrides() {
        use crate::generated::*;
        let mut model = installed_settings_model();
        let request = &mut model.draft.as_mut().unwrap().workflows.train.request;
        let global = request.recipe.clone();
        request.laneconfiguration.models = (1..=2)
            .map(|modelid| TrainModelSettings {
                modelid,
                seed: 42,
                recipe: global.clone(),
                coefficient: 1.0,
            })
            .collect();
        request.laneconfiguration.nextmodelid = 3;
        model.recipe_model = Some(1);
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::SGD)),
        )
        .unwrap();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Momentum(0.8)),
        )
        .unwrap();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::LrScheduler(
                TrainLrSchedulerKind::UltralyticsLinear,
            )),
        )
        .unwrap();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::WarmupBiasLr(0.04)),
        )
        .unwrap();
        let first = model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .laneconfiguration
            .models[0]
            .clone();
        model.recipe_model = Some(2);
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::Muon)),
        )
        .unwrap();
        update(
            &mut model,
            Message::Recipe(TrainRecipeSettingsEdit::Lr(0.004)),
        )
        .unwrap();
        model.recipe_model = Some(1);
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .laneconfiguration
                .models[0],
            first
        );
        update(&mut model, Message::Recipe(TrainRecipeSettingsEdit::Reset)).unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(request.recipe, global);
        assert_eq!(
            request.laneconfiguration.models[0].recipe.optimizer,
            TrainOptimizerKind::SGD
        );
        assert!(
            !request.laneconfiguration.models[0]
                .recipe
                .overrides
                .overridden(TrainRecipeCatalogRelationField::WarmupBiasLr)
        );
        assert_eq!(
            effective_trainrecipesettings_lr(&request.laneconfiguration.models[1].recipe),
            0.004
        );
        model.recipe_model = None;
        update(&mut model, Message::UnfreezeLast(3)).unwrap();
        update(&mut model, Message::DisableAugmentationLast(5)).unwrap();
        let request = &model.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(
            (
                request.unfreezeencoderlastepochs,
                request.disableaugmentationlastepochs
            ),
            (3, 5)
        );
        assert!(train_scheduler_available(
            TrainOptimizerKind::SGD,
            TrainLrSchedulerKind::UltralyticsLinear
        ));
        assert!(!train_scheduler_available(
            TrainOptimizerKind::AdamW,
            TrainLrSchedulerKind::UltralyticsLinear
        ));
    }
}
