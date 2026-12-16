use crate::fluent_theme::Element;
use iced::Fill;
use iced::widget::{column, text, text_input};

use crate::view::shared::controls;

pub fn rgb_resize_method<'a, Message: Clone + 'a>(
    id: &'static str,
    selected: crate::generated::RgbResizeMethod,
    perceptual_downscale: Option<bool>,
    enabled: bool,
    changed: impl Fn(crate::generated::RgbResizeMethod, bool) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    use crate::generated::RgbResizeMethod;
    let selected = (
        selected,
        selected == RgbResizeMethod::Native && perceptual_downscale == Some(true),
    );
    let mut choices = controls::grid(111.0, 2);
    for (suffix, label, method, perceptual) in [
        ("native", "AVIR", RgbResizeMethod::Native, false),
        (
            "perceptual",
            "Perceptual downscaling",
            RgbResizeMethod::Native,
            true,
        ),
        (
            "torch",
            "PyTorch bilinear",
            RgbResizeMethod::TorchBilinear,
            false,
        ),
        (
            "torch_antialias",
            "PyTorch bilinear + antialias",
            RgbResizeMethod::TorchBilinearAntialias,
            false,
        ),
    ] {
        if perceptual && perceptual_downscale.is_none() {
            continue;
        }
        choices = choices.push(controls::selected_cell(
            format!("{id}.{suffix}"),
            label,
            selected == (method, perceptual),
            enabled.then(|| changed(method, perceptual)),
        ));
    }
    column![text("Resize method").size(12), choices]
        .spacing(super::FIELD_SPACING)
        .into()
}

pub fn numeric_grid<'a, Message>() -> iced::widget::Grid<'a, Message, crate::fluent_theme::Theme> {
    controls::grid(144.0, 6)
}

pub const NUMBER_WIDTH: f32 = 112.0;

pub(crate) fn labeled_field<'a, Message: 'a>(
    label: &'static str,
    control: Element<'a, Message>,
) -> Element<'a, Message> {
    // The responsive grid remeasures shorter cells at the tallest sibling's
    // height. Anchor the field to that baseline while its label wraps freely.
    column![text(label).size(12), control]
        .spacing(super::FIELD_SPACING)
        .space_between()
        .width(Fill)
        .into()
}

pub fn text_field<'a, Message: Clone + 'a>(
    label: &'static str,
    stable_field_id: u64,
    value: &'a str,
    enabled: bool,
    on_input: impl Fn(String) -> Message + 'a,
) -> Element<'a, Message> {
    labeled_field(
        label,
        text_input(label, value)
            .id(stable_field_id.to_string())
            .on_input_maybe(enabled.then_some(on_input))
            .width(Fill)
            .into(),
    )
}

pub fn number_i32<'a, Message: Clone + 'a>(
    label: &'static str,
    value: i32,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    on_input: impl Fn(i32) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    let stable_field_id = constraint.stable_field_id;
    let minimum = constraint.minimum.map_or(i32::MIN, |value| value as i32);
    let maximum = constraint.maximum.map_or(i32::MAX, |value| value as i32);
    // CLEANUP-IGNORE: Integer adapters retain their generated field type and callback without extra numeric traits.
    labeled_field(
        label,
        iced_aw::number_input(&value, minimum..=maximum, on_input)
            .id(stable_field_id.to_string())
            .ignore_scroll(true)
            .ignore_buttons(true)
            .on_input_maybe(enabled.then_some(on_input))
            .width(NUMBER_WIDTH)
            .into(),
    )
}

pub fn number_u64<'a, Message: Clone + 'a>(
    label: &'static str,
    value: u64,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    on_input: impl Fn(u64) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    let stable_field_id = constraint.stable_field_id;
    let minimum = constraint.minimum.map_or(u64::MIN, |value| value as u64);
    let maximum = constraint.maximum.map_or(u64::MAX, |value| value as u64);
    labeled_field(
        label,
        iced_aw::number_input(&value, minimum..=maximum, on_input)
            .id(stable_field_id.to_string())
            .ignore_scroll(true)
            .ignore_buttons(true)
            .on_input_maybe(enabled.then_some(on_input))
            .width(NUMBER_WIDTH)
            .into(),
    )
}

pub fn number_f32<'a, Message: Clone + 'a>(
    label: &'static str,
    value: f32,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    on_input: impl Fn(f32) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    number_f32_input(label, value, constraint, enabled, false, on_input)
}

pub fn decimal_f32<'a, Message: Clone + 'a>(
    label: &'static str,
    value: f32,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    on_input: impl Fn(f32) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    number_f32_input(label, value, constraint, enabled, true, on_input)
}

fn number_f32_input<'a, Message: Clone + 'a>(
    label: &'static str,
    value: f32,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    typed_only: bool,
    on_input: impl Fn(f32) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    let stable_field_id = constraint.stable_field_id;
    let minimum = constraint.minimum.map_or(f32::MIN, |value| value as f32);
    let maximum = constraint.maximum.map_or(f32::MAX, |value| value as f32);
    labeled_field(
        label,
        iced_aw::number_input(&value, minimum..=maximum, on_input)
            .id(stable_field_id.to_string())
            .step(0.01)
            .typed_only(typed_only)
            .ignore_scroll(true)
            .ignore_buttons(true)
            .on_input_maybe(enabled.then_some(on_input))
            .width(NUMBER_WIDTH)
            .into(),
    )
}

pub fn number_f64<'a, Message: Clone + 'a>(
    label: &'static str,
    value: f64,
    constraint: crate::generated::SettingsLeafConstraint,
    enabled: bool,
    on_input: impl Fn(f64) -> Message + Copy + 'a,
) -> Element<'a, Message> {
    let stable_field_id = constraint.stable_field_id;
    let minimum = constraint.minimum.unwrap_or(f64::MIN);
    let maximum = constraint.maximum.unwrap_or(f64::MAX);
    labeled_field(
        label,
        iced_aw::number_input(&value, minimum..=maximum, on_input)
            .id(stable_field_id.to_string())
            .step(0.0001)
            .ignore_scroll(true)
            .ignore_buttons(true)
            .on_input_maybe(enabled.then_some(on_input))
            .width(NUMBER_WIDTH)
            .into(),
    )
}

/// Calculated facts keep the numeric field geometry without an editable outline.
pub fn read_only<'a, Message: Clone + 'a>(
    label: &'static str,
    id: impl Into<String>,
    value: String,
) -> Element<'a, Message> {
    labeled_field(
        label,
        text_input("", &value)
            .id(id.into())
            .style(|theme, _| {
                let mut style = iced_fluent_theme::text_input::default(
                    theme,
                    iced::widget::text_input::Status::Active,
                );
                style.border.color = iced::Color::TRANSPARENT;
                style
            })
            .width(NUMBER_WIDTH)
            .into(),
    )
}

pub fn execution_facts<'a>(
    feature: crate::generated::FeatureId,
    training_validation: bool,
    model: &'a crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Option<&'a crate::generated::ExecutionFacts> {
    use crate::generated::FeatureId;
    let accepted = model.settings_snapshot.as_ref()?;
    let draft = settings.draft.as_ref()?;
    let matching = match feature {
        FeatureId::Train => {
            draft.workflows.train.request == accepted.settingsstate.workflows.train.request
        }
        FeatureId::Validate => {
            draft.workflows.validate.request == accepted.settingsstate.workflows.validate.request
        }
        FeatureId::Predict => {
            draft.workflows.predict.request == accepted.settingsstate.workflows.predict.request
        }
        _ => false,
    };
    if !matching || (feature == FeatureId::Train && settings.training_membership_pending()) {
        return None;
    }
    let admitted = model
        .current_native_operation(feature)
        .and_then(|operation| {
            let facts = match feature {
                FeatureId::Train => {
                    let state = model.workflow.training.as_ref()?;
                    let execution = state.sources.execution.as_ref()?;
                    if training_validation {
                        &execution.validation
                    } else {
                        &execution.training
                    }
                }
                FeatureId::Validate => {
                    let state = model.workflow.validation.as_ref()?;
                    &state.execution
                }
                FeatureId::Predict => {
                    let state = model.predict_snapshot.as_ref()?;
                    &state.execution
                }
                _ => return None,
            };
            (facts.operationgeneration == operation.generationfrontier
                && facts.admittedcapacity > 0)
                .then_some(facts)
        });
    if admitted.is_some() {
        return admitted;
    }
    // Training's configured batch math is independent of worker startup and
    // physical lane admission. Never substitute a previous run's capacity.
    if feature != FeatureId::Train && model.primary_action_active(feature) {
        return None;
    }
    let facts = match feature {
        FeatureId::Train if training_validation => &accepted.trainingvalidationexecution,
        FeatureId::Train => &accepted.trainexecution,
        FeatureId::Validate => &accepted.validationexecution,
        FeatureId::Predict => &accepted.predictionexecution,
        _ => return None,
    };
    (facts.settingsrevision == accepted.revision).then_some(facts)
}

pub(crate) fn admitted_training<'a>(
    model: &'a crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Option<&'a crate::generated::TrainingExecutionFacts> {
    use crate::generated::FeatureId;
    let snapshot = model.settings_snapshot.as_ref()?;
    let current = model.current_native_operation(FeatureId::Train)?;
    let facts = model
        .workflow
        .training
        .as_ref()?
        .sources
        .execution
        .as_ref()?;
    (current.active
        && current.generationfrontier == facts.training.operationgeneration
        && snapshot.revision == facts.training.settingsrevision
        && facts.training.admittedcapacity > 0
        && !facts.rankbatches.is_empty()
        && !settings.training_membership_pending()
        && settings.draft.as_ref()?.workflows.train == snapshot.settingsstate.workflows.train)
        .then_some(facts)
}

pub fn rank_batch<'a, Message: Clone + 'a>(
    model: &crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Element<'a, Message> {
    if let Some(facts) = admitted_training(model, settings) {
        let lower = facts.rankbatches.iter().min().unwrap();
        let upper = facts.rankbatches.iter().max().unwrap();
        let value = if lower == upper {
            lower.to_string()
        } else {
            format!("{lower}–{upper}")
        };
        return read_only("Admitted batch / worker", "train.rank_batch", value);
    }
    let value = execution_facts(crate::generated::FeatureId::Train, false, model, settings)
        .and_then(|_| model.settings_snapshot.as_ref())
        .map_or_else(
            || "Updating".into(),
            |snapshot| {
                let facts = &snapshot.trainingbatchdistribution;
                if facts.minimumrankbatch == facts.maximumrankbatch {
                    facts.minimumrankbatch.to_string()
                } else {
                    format!("{}–{}", facts.minimumrankbatch, facts.maximumrankbatch)
                }
            },
        );
    read_only("Starting batch / worker", "train.rank_batch", value)
}

pub fn effective_batch<'a, Message: Clone + 'a>(
    feature: crate::generated::FeatureId,
    validation: bool,
    model: &crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Element<'a, Message> {
    let facts = execution_facts(feature, validation, model, settings);
    let label = if feature == crate::generated::FeatureId::Train && !validation {
        "Effective batch / model update"
    } else if facts.is_some_and(|facts| facts.admittedcapacity > 0) {
        "Effective batch (admitted)"
    } else {
        "Effective batch (pre-admission)"
    };
    read_only(
        label,
        format!("{feature:?}.{validation}.effective_batch"),
        facts.map_or_else(
            || "Updating".into(),
            |facts| facts.effectivebatchpermodel.to_string(),
        ),
    )
}

pub fn toggle<'a, Message: Clone + 'a>(
    label: &'static str,
    value: bool,
    enabled: bool,
    on_toggle: impl Fn(bool) -> Message + 'a,
) -> Element<'a, Message> {
    controls::toggle_cell(label, value, enabled, on_toggle).into()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wrapped_numeric_labels_share_their_row_input_baseline() {
        use iced::advanced::{layout, renderer::Headless, widget};
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .unwrap();
        let mut form: Element<'_, ()> = controls::grid(120.0, 2)
            .push(labeled_field(
                "Global batch across all selected training devices",
                text_input("", "32").into(),
            ))
            .push(labeled_field("Epochs", text_input("", "80").into()))
            .push(labeled_field("Training lanes", text_input("", "2").into()))
            .into();
        let mut tree = widget::Tree::empty();
        tree.diff(&mut form);
        let bounds = layout::Limits::new(iced::Size::ZERO, iced::Size::new(270.0, 800.0));
        let node = form.as_widget_mut().layout(&mut tree, &renderer, &bounds);
        let cells = node.children();
        assert_eq!(cells.len(), 3);
        let wrapped = cells[0].children()[0].bounds();
        let short = cells[1].children()[0].bounds();
        assert!(wrapped.height > short.height + 8.0);
        let inputs = cells
            .iter()
            .map(|cell| {
                let field = cell.children()[1].bounds();
                cell.bounds().y + field.y + field.height
            })
            .collect::<Vec<_>>();
        assert!((inputs[0] - inputs[1]).abs() <= 1.0);
        assert!(inputs[2] > inputs[1] + short.height);
    }

    #[test]
    fn effective_facts_require_matching_drafts_revisions_and_admitted_generation() {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        assert_eq!(
            [
                snapshot.settingsstate.workflows.train.request.lanes,
                snapshot
                    .settingsstate
                    .workflows
                    .train
                    .request
                    .validationlanes,
                snapshot.settingsstate.workflows.validate.request.lanes,
                snapshot.settingsstate.workflows.predict.request.lanes
            ],
            [1; 4]
        );
        snapshot.trainexecution.settingsrevision = snapshot.revision;
        snapshot.trainexecution.effectivebatchpermodel = 24;
        snapshot.trainexecution.aggregateroundimages = 72;
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(snapshot);
        assert_eq!(
            execution_facts(FeatureId::Train, false, &model, &settings)
                .unwrap()
                .effectivebatchpermodel,
            24
        );
        settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .train
            .request
            .batchsize += 1;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        settings.install(model.settings_snapshot.as_ref().unwrap());
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .trainexecution
            .settingsrevision += 1;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        let state = model.workflow.training.as_mut().unwrap();
        state.local.active = true;
        state.local.generationfrontier = 7;
        let mut execution = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .trainexecution
            .clone();
        execution.operationgeneration = 6;
        execution.admittedcapacity = 2;
        let mut retained = crate::view_model::test_support::saved_training_run(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .clone(),
        )
        .run
        .unwrap()
        .execution;
        retained.training = execution.clone();
        retained.validation = execution;
        state.sources.execution = Some(retained);
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        // CLEANUP-IGNORE: This field access changes generation; the later access independently changes admitted capacity.
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .execution
            .as_mut()
            .unwrap()
            .training
            .operationgeneration = 7;
        assert_eq!(
            execution_facts(FeatureId::Train, false, &model, &settings)
                .unwrap()
                .admittedcapacity,
            2
        );
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .execution
            .as_mut()
            .unwrap()
            .training
            .admittedcapacity = 0;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
    }

    #[test]
    fn new_preparation_cannot_display_a_completed_operations_retained_capacity() {
        use crate::generated::*;
        use crate::view_model::{PendingStart, StartInputs, StartPreparation};
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            let mut model = crate::view_model::test_support::bootstrapped();
            let snapshot = model.settings_snapshot.as_mut().unwrap();
            for facts in [
                &mut snapshot.trainexecution,
                &mut snapshot.trainingvalidationexecution,
                &mut snapshot.validationexecution,
                &mut snapshot.predictionexecution,
            ] {
                facts.settingsrevision = snapshot.revision;
                facts.effectivebatchpermodel = 11;
            }
            let mut settings = crate::view::settings::SettingsModel::default();
            settings.install(snapshot);
            let retained = crate::view_model::test_support::saved_training_run(
                snapshot.settingsstate.workflows.train.request.clone(),
            )
            .run
            .unwrap()
            .execution;
            model.workflow.training.as_mut().unwrap().sources.execution = Some(retained);
            fn runtime(
                model: &mut crate::view_model::ApplicationModel,
                feature: FeatureId,
            ) -> (&mut ComputeUiState, &mut ExecutionFacts) {
                match feature {
                    FeatureId::Train => {
                        let state = model.workflow.training.as_mut().unwrap();
                        (
                            &mut state.local,
                            &mut state.sources.execution.as_mut().unwrap().training,
                        )
                    }
                    FeatureId::Validate => {
                        let state = model.workflow.validation.as_mut().unwrap();
                        (&mut state.operation, &mut state.execution)
                    }
                    FeatureId::Predict => {
                        let state = model.predict_snapshot.as_mut().unwrap();
                        (&mut state.operation, &mut state.execution)
                    }
                    _ => unreachable!(),
                }
            }
            let (operation, facts) = runtime(&mut model, feature);
            operation.active = false;
            operation.generationfrontier = 7;
            facts.operationgeneration = 7;
            facts.admittedcapacity = 3;
            facts.effectivebatchpermodel = 99;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .unwrap()
                    .effectivebatchpermodel,
                11
            );
            model.workflow.pending_start = Some(PendingStart {
                feature,
                inputs: StartInputs::capture(settings.draft.as_ref().unwrap(), feature).unwrap(),
                preparation: StartPreparation::Waiting,
                resume_checkpoint: None,
                validation_preview: default_request_validationStartpreview().unwrap(),
                prediction_preview: default_request_predictStartpreview().unwrap(),
                prediction_saving: default_request_predictStartsaving().unwrap(),
                prediction_population: 0,
            });
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            let (operation, _) = runtime(&mut model, feature);
            operation.active = true;
            operation.generationfrontier = 8;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            let (_, facts) = runtime(&mut model, feature);
            facts.operationgeneration = 8;
            facts.admittedcapacity = 0;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            runtime(&mut model, feature).1.admittedcapacity = 2;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .unwrap()
                    .effectivebatchpermodel,
                99
            );
            if feature == FeatureId::Train {
                assert_eq!(
                    execution_facts(feature, true, &model, &settings)
                        .unwrap()
                        .effectivebatchpermodel,
                    11
                );
                let facts = &mut model
                    .workflow
                    .training
                    .as_mut()
                    .unwrap()
                    .sources
                    .execution
                    .as_mut()
                    .unwrap()
                    .validation;
                facts.operationgeneration = 8;
                facts.admittedcapacity = 1;
                facts.effectivebatchpermodel = 5;
                assert_eq!(
                    execution_facts(feature, true, &model, &settings)
                        .unwrap()
                        .effectivebatchpermodel,
                    5
                );
                settings.resize_training_models(2).unwrap();
                assert!(execution_facts(feature, false, &model, &settings).is_none());
                assert!(execution_facts(feature, true, &model, &settings).is_none());
            }
        }
    }
}
