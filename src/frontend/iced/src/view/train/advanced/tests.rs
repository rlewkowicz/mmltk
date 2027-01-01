use super::*;
use crate::application_codec::{FromApplicationValue, Value};
use crate::generated::{
    TrainAssignmentKind, TrainRecipeCatalogRelationField, TrainRecipeSettingsEdit,
    settings_access::{
        FieldEdit, field_workflows::field_train::field_request as train_request,
        field_workflows::field_train::field_request::field_gpu_augmentation as augmentation,
    },
};
use crate::view_model::test_support::bootstrapped;

fn installed_settings_model() -> SettingsModel {
    let mut settings = crate::view::settings::installed_settings_model();
    settings.prepare_workspace_edits(&bootstrapped(), Some(FeatureId::Train));
    settings
}

fn edit(
    model: &mut SettingsModel,
    change: impl FnOnce(TrainDraft<'_>) -> Result<FieldEdit, String>,
) -> Result<Option<EditSchedule>, String> {
    let draft = TrainDraft::new(model.draft.as_ref().unwrap(), true, model.scope());
    let action = Action::Edit(EditCadence::Debounced, change(draft));
    update(model, action)
}

fn rendered(model: &SettingsModel) -> crate::gui_inspector::Snapshot {
    let mut application = bootstrapped();
    application.model_snapshot = None;
    crate::gui_inspector::Snapshot::inspect(
        view(model, true, &application),
        &crate::test_support::widgets::renderer(),
        iced::Size::new(840.0, 18000.0),
    )
}

fn recipe(optimizer: TrainOptimizerKind) -> &'static crate::generated::TrainRecipeCatalogEntry {
    crate::generated::TRAIN_RECIPE_CATALOG
        .iter()
        .find(|recipe| recipe.optimizer == optimizer)
        .unwrap_or_else(|| &crate::generated::TRAIN_RECIPE_CATALOG[0])
}

fn effective_scheduler(request: &crate::generated::TrainRequest) -> TrainLrSchedulerKind {
    crate::generated::effective_trainrecipesettings_lrscheduler(&request.recipe)
}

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
        edit(&mut model, |draft| {
            draft
                .bind(train_request::field_use_ema::FIELD)
                .edit(enabled)
        })
        .unwrap();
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
    edit(&mut model, |draft| {
        draft.bind(augmentation::field_enabled::FIELD).edit(false)
    })
    .unwrap();
    edit(&mut model, |draft| {
        draft
            .bind(augmentation::field_perceptual_downscale::FIELD)
            .edit(true)
    })
    .unwrap();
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
    edit(&mut model, |draft| {
        draft.bind(augmentation::field_enabled::FIELD).edit(true)
    })
    .unwrap();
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
    let mut model = installed_settings_model();
    let captured = crate::view_model::test_support::pending_start(
        model.draft.as_ref().unwrap(),
        FeatureId::Train,
    )
    .inputs;
    for value in [0.0, 0.1234] {
        edit(&mut model, |draft| {
            draft
                .bind(augmentation::field_copy_paste_probability::FIELD)
                .edit(value)
        })
        .unwrap();
    }
    assert!(!captured.matches(model.draft.as_ref().unwrap()));
    edit(&mut model, |draft| {
        draft.bind(augmentation::field_enabled::FIELD).edit(false)
    })
    .unwrap();
    edit(&mut model, |draft| {
        draft.bind(augmentation::field_enabled::FIELD).edit(true)
    })
    .unwrap();
    let request = &model.draft.as_ref().unwrap().workflows.train.request;
    assert_eq!(request.gpuaugmentation.copypasteprobability, 0.1234);
    let edits = model.take_request([true; 3]).unwrap();
    assert_eq!(edits.updates.len(), 2);
    assert_eq!(
        edits.updates[0],
        crate::generated::update_workflowstrainrequestgpuaugmentationcopypasteprobability(0.1234)
    );
    let before = model.draft.clone();
    model.execution_edit_locked[0] = true;
    assert!(
        edit(&mut model, |draft| draft
            .bind(augmentation::field_copy_paste_probability::FIELD)
            .edit(1.0))
        .is_err()
    );
    assert_eq!(model.draft, before);
}

#[test]
fn captured_start_detects_independent_resampling_edits() {
    use crate::generated::FeatureId;
    use crate::view_model::StartInputs;
    let mut model = installed_settings_model();
    let captured = crate::view_model::test_support::pending_start(
        model.draft.as_ref().unwrap(),
        FeatureId::Train,
    )
    .inputs;
    assert!(captured.matches(model.draft.as_ref().unwrap()));
    edit(&mut model, |draft| {
        draft
            .bind(augmentation::field_perceptual_downscale::FIELD)
            .edit(true)
    })
    .unwrap();
    assert!(!captured.matches(model.draft.as_ref().unwrap()));
    edit(&mut model, |draft| {
        draft
            .bind(augmentation::field_perceptual_downscale::FIELD)
            .edit(false)
    })
    .unwrap();
    assert!(captured.matches(model.draft.as_ref().unwrap()));
    crate::view::train::dataset::update(
        &mut model,
        crate::view::train::dataset::Action::ResizeInvoke(
            crate::generated::RgbResizeMethod::Native,
            true,
        ),
    )
    .unwrap();
    assert!(!captured.matches(model.draft.as_ref().unwrap()));
    let StartInputs::Train {
        settings: original, ..
    } = captured
    else {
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
        Action::TrainRecipe(TrainRecipeSettingsEdit::Lr(0.002)),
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

    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::Reset),
    )
    .unwrap();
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
        Action::TrainRecipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::Muon)),
    )
    .unwrap();
    let request = &model.draft.as_ref().unwrap().workflows.train.request;
    assert_eq!(
        effective_scheduler(request),
        recipe(TrainOptimizerKind::Muon).lrscheduler
    );

    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::LrScheduler(
            TrainLrSchedulerKind::Cosine,
        )),
    )
    .unwrap();
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::Optimizer(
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
fn training_settings_show_the_unavailable_card_without_a_draft() {
    let display = rendered(&SettingsModel::default());
    assert_eq!(
        display.texts().collect::<Vec<_>>(),
        ["Training settings", "Training settings unavailable"]
    );
    assert!(display.focusable_ids().is_empty());
}

#[test]
fn advanced_choice_sources_are_the_generated_recipe_and_enum_inventories() {
    let display = rendered(&installed_settings_model());
    for recipe in crate::generated::TRAIN_RECIPE_CATALOG {
        let id = format!("train.recipe.optimizer.{:?}", recipe.optimizer);
        assert!(
            display
                .text_under(&id)
                .is_some_and(|label| !label.is_empty()),
            "{id}"
        );
    }
    for scheduler in crate::generated::TRAIN_LR_SCHEDULER_KIND_VALUES {
        let id = format!("train.recipe.scheduler.{scheduler:?}");
        assert!(
            display
                .text_under(&id)
                .is_some_and(|label| !label.is_empty()),
            "{id}"
        );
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
        Action::TrainRecipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::SGD)),
    )
    .unwrap();
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::Momentum(0.8)),
    )
    .unwrap();
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::LrScheduler(
            TrainLrSchedulerKind::UltralyticsLinear,
        )),
    )
    .unwrap();
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::WarmupBiasLr(0.04)),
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
        Action::TrainRecipe(TrainRecipeSettingsEdit::Optimizer(TrainOptimizerKind::Muon)),
    )
    .unwrap();
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::Lr(0.004)),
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
    update(
        &mut model,
        Action::TrainRecipe(TrainRecipeSettingsEdit::Reset),
    )
    .unwrap();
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
    edit(&mut model, |draft| {
        draft
            .bind(train_request::field_unfreeze_encoder_last_epochs::FIELD)
            .edit(3)
    })
    .unwrap();
    edit(&mut model, |draft| {
        draft
            .bind(train_request::field_disable_augmentation_last_epochs::FIELD)
            .edit(5)
    })
    .unwrap();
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

fn decode_match_free_rho(rho: f32) -> Result<crate::generated::MatchFreeSupervisionConfig, String> {
    crate::generated::MatchFreeSupervisionConfig::from_application_value(Value::Object(vec![
        ("rho".into(), Value::Float(rho.into())),
        ("correspondence_weight".into(), Value::Float(1.0)),
        ("query_weight".into(), Value::Float(1.0)),
    ]))
}

fn decode_denoising_scales(
    center: f32,
    size: f32,
) -> Result<crate::generated::DenoisingSupervisionConfig, String> {
    crate::generated::DenoisingSupervisionConfig::from_application_value(Value::Object(vec![
        ("enabled".into(), Value::Bool(true)),
        ("groups".into(), Value::Unsigned(5)),
        ("label_noise_ratio".into(), Value::Float(0.2)),
        ("center_noise_scale".into(), Value::Float(center.into())),
        ("size_noise_scale".into(), Value::Float(size.into())),
    ]))
}

#[test]
fn generated_inventory_constraints_and_debounced_local_edits_drive_the_component() {
    assert_eq!(crate::generated::TRAIN_ASSIGNMENT_KIND_VALUES.len(), 2);
    for open_unit in [
        crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreerho(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingcenternoisescale(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingsizenoisescale(),
    ] {
        assert!(open_unit.minimum.is_some_and(|value| value > 0.0));
        assert!(open_unit.maximum.is_some_and(|value| value < 1.0));
        assert_eq!(
            open_unit.minimum.map(|value| value as f32),
            Some(f32::from_bits(1))
        );
        assert_eq!(
            open_unit.maximum.map(|value| value as f32),
            Some(f32::from_bits(1.0_f32.to_bits() - 1))
        );
    }
    let predecessor = f32::from_bits(1.0_f32.to_bits() - 1);
    assert!(decode_match_free_rho(predecessor).is_ok());
    assert!(decode_match_free_rho(1.0).is_err());
    assert!(decode_denoising_scales(f32::from_bits(1), predecessor).is_ok());
    assert!(decode_denoising_scales(1.0, predecessor).is_err());
    assert!(decode_denoising_scales(predecessor, 1.0).is_err());

    let mut model = installed_settings_model();
    let train = &mut model.draft.as_mut().unwrap().workflows.train;
    let preset = native::RFDETR_PRESET_CATALOG
        .iter()
        .find(|preset| preset.trainingcapabilities.matchfree)
        .expect("a Match-Free preset");
    train.modelsource = native::ModelSelectionSource::Canonical;
    train.request.presetname = preset.presetname.to_string();
    let schedule = update(
        &mut model,
        Action::TrainAssign(TrainAssignmentKind::MatchFree),
    )
    .unwrap();
    assert!(matches!(schedule, Some(EditSchedule::Debounce(_))));
    assert_eq!(
        model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .trainingsupervision
            .assignment,
        TrainAssignmentKind::MatchFree
    );
    let rho =
        native::constraint_workflowstrainrequesttrainingsupervisionmatchfreerho().stable_field_id;
    assert!(
        rendered(&model)
            .private_field_bounds(Some(&rho.to_string()))
            .is_some()
    );
    let schedule = update(&mut model, Action::TrainDenoise(true)).unwrap();
    assert!(matches!(schedule, Some(EditSchedule::Debounce(_))));
    assert!(
        model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .trainingsupervision
            .denoising
            .enabled
    );
}

#[test]
fn every_visible_control_has_a_stable_identity() {
    for constraint in [
        crate::generated::constraint_workflowstrainrequesttrainingsupervisionassignment(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreerho(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreecorrespondenceweight(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreequeryweight(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingenabled(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisinggroups(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisinglabelnoiseratio(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingcenternoisescale(),
        crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingsizenoisescale(),
    ] {
        assert_ne!(constraint.stable_field_id, 0);
    }
}
