use super::{controls, source_transfer};
use crate::fluent_theme::{Element, FIELD_SPACING};
use crate::generated::{
    self, CalibrationSource, DeploymentPrecision, FeatureId, InferenceArtifactKind,
    ModelArtifactInputKind, ModelSelectionSource,
};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::workflow::fields;
use iced::widget::{column, text};

#[derive(Debug, Clone)]
pub enum Message {
    Enabled(bool),
    Precision(DeploymentPrecision),
    Backend(InferenceArtifactKind),
    Batch(i32),
    Maximum(i32),
    Source(CalibrationSource),
    Transfer(generated::SourceTransfer),
    Path(String),
    Limit(i32),
    Browse(u64),
}

pub fn precision_label(precision: DeploymentPrecision) -> &'static str {
    match precision {
        DeploymentPrecision::Float32 => "FP32",
        DeploymentPrecision::Float16 => "FP16",
        DeploymentPrecision::MixedInt8Float16 => "Mixed INT8/FP16",
    }
}

fn source_label(source: CalibrationSource) -> &'static str {
    match source {
        CalibrationSource::ImageDirectory => "Image directory",
        CalibrationSource::NormalizedArray => "Normalized array",
        CalibrationSource::CompiledDataset => "Compiled dataset",
        CalibrationSource::TrainingSplit => "Selected training split",
    }
}

pub fn provenance(fact: Option<&generated::DeploymentArtifactFact>) -> String {
    let Some(fact) = fact else {
        return "Artifact precision · provenance unavailable".into();
    };
    let mut label = format!(
        "Artifact precision · {} · {}",
        precision_label(fact.precision),
        fact.recipe
    );
    if fact.calibrationrows > 0 {
        label.push_str(&format!(" · {} calibration rows", fact.calibrationrows));
    }
    label
}

fn choice(
    id: String,
    label: &'static str,
    selected: bool,
    editable: bool,
    message: Message,
) -> Element<'static, Message> {
    controls::selected_cell(
        id,
        text(if selected {
            format!("✓ {label}")
        } else {
            label.to_owned()
        }),
        selected,
        (editable && !selected).then_some(message),
    )
    .into()
}

pub fn view<'a>(
    feature: FeatureId,
    settings: &SettingsModel,
    editable: bool,
) -> Element<'a, Message> {
    let Some(draft) = settings.draft.as_ref() else {
        return column![].into();
    };
    let live = (feature == FeatureId::Live).then_some(&draft.workflows.live);
    if live.is_some_and(|live| live.engine == InferenceArtifactKind::Weights) {
        return column![].into();
    }
    let supplied = live.is_some_and(|live| {
        live.modelsource == ModelSelectionSource::Custom
            && matches!(
                live.modelinput,
                ModelArtifactInputKind::Onnx | ModelArtifactInputKind::TensorRt
            )
    });
    let as_supplied = supplied && live.is_some_and(|live| live.request.deployment.is_none());
    let serialized =
        supplied && live.is_some_and(|live| live.modelinput == ModelArtifactInputKind::TensorRt);
    let mut body = column![].spacing(FIELD_SPACING);
    if let Some(binding) =
        generated::deployment_enabled_binding(feature, draft).filter(|_| live.is_none())
    {
        let label = if feature == FeatureId::Train {
            "Deploy selected model after training"
        } else {
            "Prepare deployment artifact"
        };
        let enabled = binding.deployment.value;
        body = body.push(
            controls::toggle_cell(label, enabled, editable, Message::Enabled)
                .id("deployment.enabled"),
        );
        if !enabled {
            return super::card("Deployment", "", body);
        }
    }
    let Some(build) = generated::deployment_build_binding(feature, draft) else {
        return column![].into();
    };
    let target = match feature {
        FeatureId::Validate => Some(draft.workflows.validate.request.deploymentbackend),
        FeatureId::Predict => Some(
            draft
                .workflows
                .predict
                .request
                .backend
                .unwrap_or(InferenceArtifactKind::TensorRt),
        ),
        _ => None,
    };
    if let Some(target) = target {
        let mut targets = controls::grid(90.0, 2);
        for (kind, name) in [
            (InferenceArtifactKind::Onnx, "ONNX"),
            (InferenceArtifactKind::TensorRt, "TensorRT"),
        ] {
            targets = targets.push(choice(
                format!("deployment.backend.{kind:?}"),
                name,
                kind == target,
                editable,
                Message::Backend(kind),
            ));
        }
        body = body.push(text("Execution backend")).push(targets);
    }
    let mut precisions = controls::grid(98.0, 3);
    if supplied {
        precisions = precisions.push(choice(
            "deployment.supplied".into(),
            "As supplied",
            as_supplied,
            editable,
            Message::Enabled(false),
        ));
    }
    for &kind in generated::DEPLOYMENT_PRECISION_VALUES
        .iter()
        .filter(|_| !serialized)
    {
        precisions = precisions.push(choice(
            format!("deployment.precision.{kind:?}"),
            precision_label(kind),
            !as_supplied && build.precision.value == kind,
            editable,
            Message::Precision(kind),
        ));
    }
    body = body
        .push(text(if live.is_some() {
            "Precision"
        } else {
            "Graph precision"
        }))
        .push(precisions);
    if as_supplied || serialized {
        return body.into();
    }
    body = body.push(fields::number_i32(
        "Fixed batch / profile optimum",
        build.batchsize.value,
        build.batchsize.constraint,
        editable,
        Message::Batch,
    ));
    if build.precision.value == DeploymentPrecision::MixedInt8Float16 {
        let calibration =
            generated::calibration_binding(feature, draft).expect("deployment calibration fields");
        let mut sources = controls::grid(110.0, 2);
        for &source in generated::CALIBRATION_SOURCE_VALUES {
            if source == CalibrationSource::TrainingSplit && feature != FeatureId::Train {
                continue;
            }
            sources = sources.push(choice(
                format!("deployment.source.{source:?}"),
                source_label(source),
                calibration.source.value == source,
                editable,
                Message::Source(source),
            ));
        }
        body = body.push(text("Calibration source")).push(sources);
        if matches!(
            calibration.source.value,
            CalibrationSource::CompiledDataset | CalibrationSource::TrainingSplit
        ) {
            let transfers = source_transfer::choices(
                &calibration.sourcetransfer,
                |id, label, selected, transfer| {
                    choice(id, label, selected, editable, Message::Transfer(transfer))
                },
            );
            body = body.push(text("Calibration transfer")).push(transfers);
        }
        if calibration.source.value != CalibrationSource::TrainingSplit {
            let id = calibration.path.constraint.stable_field_id;
            body = body
                .push(
                    iced::widget::text_input("Calibration path", &calibration.path.value)
                        .id(id.to_string())
                        .on_input_maybe(editable.then_some(Message::Path)),
                )
                .push(
                    controls::action_cell(
                        "Browse calibration source",
                        editable.then_some(Message::Browse(id)),
                    )
                    .id(format!("dialog.{id}")),
                );
        }
        if calibration.source.value != CalibrationSource::NormalizedArray {
            body = body.push(fields::number_i32(
                "Calibration image limit",
                calibration.imagelimit.value,
                calibration.imagelimit.constraint,
                editable,
                Message::Limit,
            ));
        }
    } else {
        body = body.push(fields::number_i32(
            "Maximum dynamic batch (0 for fixed)",
            build.maximumbatchsize.value,
            build.maximumbatchsize.constraint,
            editable,
            Message::Maximum,
        ));
    }
    if live.is_some() {
        body.into()
    } else {
        super::card("Deployment", "", body)
    }
}

pub fn update(
    feature: FeatureId,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<EditSchedule, String> {
    let draft = settings.draft.as_ref().ok_or("Settings unavailable")?;
    let build =
        || generated::deployment_build_binding(feature, draft).ok_or("Deployment unavailable");
    let calibration =
        || generated::calibration_binding(feature, draft).ok_or("Calibration unavailable");
    match message {
        Message::Enabled(value) => {
            let enabled = generated::deployment_enabled_binding(feature, draft)
                .ok_or("Deployment unavailable")?;
            settings.edit_group(EditCadence::Immediate, |draft| {
                let mut edits = vec![(enabled.deployment.edit)(draft, value)];
                if value
                    && feature == FeatureId::Predict
                    && draft.workflows.predict.request.backend
                        == Some(InferenceArtifactKind::Weights)
                {
                    edits.push(generated::edit_workflowspredictrequestbackend(
                        draft,
                        Some(InferenceArtifactKind::TensorRt),
                    ));
                }
                edits
            })
        }
        Message::Precision(value) => {
            let build = build()?;
            let mixed = value == DeploymentPrecision::MixedInt8Float16;
            let train_split = if mixed && feature == FeatureId::Train {
                Some(calibration()?.source.edit)
            } else {
                None
            };
            settings.edit_group(EditCadence::Immediate, |draft| {
                let mut edits = vec![
                    (build.precision.edit)(draft, value),
                    (build.calibration.edit)(draft, mixed),
                ];
                if mixed {
                    edits.push((build.maximumbatchsize.edit)(draft, 0));
                    if let Some(edit) = train_split {
                        edits.push(edit(draft, CalibrationSource::TrainingSplit));
                    }
                }
                edits
            })
        }
        Message::Backend(kind) if feature == FeatureId::Predict => settings
            .edit(EditCadence::Immediate, |draft| {
                generated::edit_workflowspredictrequestbackend(draft, Some(kind))
            }),
        Message::Backend(kind) if feature == FeatureId::Validate => settings
            .edit(EditCadence::Immediate, |draft| {
                generated::edit_workflowsvalidaterequestdeploymentbackend(draft, kind)
            }),
        Message::Backend(_) => Err("Execution backend unavailable".into()),
        Message::Batch(value) | Message::Maximum(value) | Message::Limit(value) => {
            let edit = match message {
                Message::Batch(_) => build()?.batchsize.edit,
                Message::Maximum(_) => build()?.maximumbatchsize.edit,
                _ => calibration()?.imagelimit.edit,
            };
            settings.edit(EditCadence::Debounced, |draft| edit(draft, value))
        }
        Message::Source(source) => {
            let calibration = calibration()?;
            settings.edit_group(EditCadence::Immediate, |draft| {
                [
                    (calibration.source.edit)(draft, source),
                    (calibration.path.edit)(draft, String::new()),
                ]
            })
        }
        Message::Transfer(value) => {
            let edit = calibration()?.sourcetransfer.edit;
            settings.edit(EditCadence::Immediate, |draft| edit(draft, value))
        }
        Message::Path(value) => {
            let edit = calibration()?.path.edit;
            settings.edit(EditCadence::Debounced, |draft| edit(draft, value))
        }
        Message::Browse(_) => unreachable!("file dialog is routed by the workflow"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn calibration_edits_keep_independent_transfer_ids_across_settings_transport() {
        use crate::application_codec::{FromApplicationValue, IntoApplicationValue};
        use crate::generated::{GuiSettingsState, SettingsFieldValue, SourceTransfer};

        let feature = FeatureId::Train;
        let mut settings = crate::view::settings::installed_settings_model();
        let draft = settings.draft.as_ref().unwrap();
        let loading = generated::data_loading_binding(feature, draft)
            .unwrap()
            .sourcetransfer;
        let calibration = generated::calibration_binding(feature, draft)
            .unwrap()
            .sourcetransfer;
        let input_id = loading.constraint.stable_field_id;
        let calibration_id = calibration.constraint.stable_field_id;
        assert_ne!(input_id, calibration_id);
        for message in [
            Message::Enabled(true),
            Message::Precision(DeploymentPrecision::MixedInt8Float16),
            Message::Transfer(SourceTransfer::DmaRequired),
        ] {
            assert_eq!(
                update(feature, &mut settings, message),
                Ok(EditSchedule::FlushNow)
            );
        }
        let encoded = settings.draft.unwrap().into_application_transport_value();
        let restored = GuiSettingsState::from_application_transport_value(encoded).unwrap();
        for (id, value) in [
            (input_id, loading.value),
            (calibration_id, SourceTransfer::DmaRequired),
        ] {
            assert_eq!(
                generated::read_settings_field(&restored, id),
                Ok(SettingsFieldValue::SourceTransfer(value))
            );
        }
    }

    #[test]
    fn live_precision_edits_prepare_automatically_and_preserve_supplied_models() {
        let mut settings = crate::view::settings::installed_settings_model();
        assert_eq!(
            settings.draft.as_ref().unwrap().workflows.live.engine,
            InferenceArtifactKind::TensorRt
        );
        assert!(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .live
                .request
                .deployment
                .is_none()
        );
        assert_eq!(
            generated::deployment_build_binding(FeatureId::Live, settings.draft.as_ref().unwrap())
                .unwrap()
                .precision
                .value,
            DeploymentPrecision::Float16
        );
        for precision in [
            DeploymentPrecision::Float32,
            DeploymentPrecision::MixedInt8Float16,
            DeploymentPrecision::Float16,
        ] {
            update(
                FeatureId::Live,
                &mut settings,
                Message::Precision(precision),
            )
            .unwrap();
            let build = settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .live
                .request
                .deployment
                .as_ref()
                .unwrap();
            assert_eq!(build.precision, precision);
            assert_eq!(
                build.calibration.is_some(),
                precision == DeploymentPrecision::MixedInt8Float16
            );
            assert_eq!(build.maximumbatchsize, 0);
        }
        for path in ["/model.onnx", "/model.engine"] {
            update(
                FeatureId::Live,
                &mut settings,
                Message::Precision(DeploymentPrecision::Float32),
            )
            .unwrap();
            crate::view::workflow::model_card::select_artifact(
                &mut settings,
                FeatureId::Live,
                path.into(),
            )
            .unwrap();
            assert!(
                settings
                    .draft
                    .as_ref()
                    .unwrap()
                    .workflows
                    .live
                    .request
                    .deployment
                    .is_none()
            );
        }
    }
}
