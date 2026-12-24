use super::{Choices, source_transfer};
use crate::fluent_theme::Element;
use crate::generated::{
    self, CalibrationSource, DeploymentPrecision, FeatureId, InferenceArtifactKind,
    ModelArtifactInputKind, ModelSelectionSource,
};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use iced::widget::column;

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

pub(crate) struct Deployment {
    pub(crate) workflow: FeatureId,
    pub(crate) editable: bool,
    pub(crate) supplied: bool,
    pub(crate) serialized: bool,
    pub(crate) as_supplied: bool,
    pub(crate) enabled: Option<generated::DeploymentEnabledBinding>,
    pub(crate) build: Option<generated::DeploymentBuildBinding>,
    pub(crate) calibration: Option<generated::CalibrationBinding>,
    pub(crate) transfer: Option<source_transfer::TransferOptions>,
    pub(crate) backends: Choices<InferenceArtifactKind>,
    pub(crate) precisions: Choices<DeploymentPrecision>,
    pub(crate) sources: Choices<CalibrationSource>,
}

impl Deployment {
    fn project(
        feature: FeatureId,
        draft: &generated::GuiSettingsState,
        editable: bool,
    ) -> Option<Self> {
        let live = (feature == FeatureId::Live).then_some(&draft.workflows.live);
        if live.is_some_and(|live| live.engine == InferenceArtifactKind::Weights) {
            return None;
        }
        let supplied = live.is_some_and(|live| {
            live.modelsource == ModelSelectionSource::Custom
                && matches!(
                    live.modelinput,
                    ModelArtifactInputKind::Onnx | ModelArtifactInputKind::TensorRt
                )
        });
        let as_supplied = supplied && live.is_some_and(|live| live.request.deployment.is_none());
        let serialized = supplied
            && live.is_some_and(|live| live.modelinput == ModelArtifactInputKind::TensorRt);
        let enabled =
            generated::deployment_enabled_binding(feature, draft).filter(|_| live.is_none());
        let disabled = enabled
            .as_ref()
            .is_some_and(|setting| !setting.deployment.value);
        let build = if disabled {
            None
        } else {
            generated::deployment_build_binding(feature, draft)
        };
        if !disabled && build.is_none() {
            return None;
        }
        let selected = build
            .as_ref()
            .filter(|_| !as_supplied)
            .map(|build| build.precision.value);
        let calibration = (selected == Some(DeploymentPrecision::MixedInt8Float16) && !serialized)
            .then(|| {
                generated::calibration_binding(feature, draft)
                    .expect("deployment calibration fields")
            });
        let transfer = calibration
            .as_ref()
            .filter(|settings| {
                matches!(
                    settings.source.value,
                    CalibrationSource::CompiledDataset | CalibrationSource::TrainingSplit
                )
            })
            .map(|settings| {
                source_transfer::TransferOptions::new(
                    feature,
                    &settings.sourcetransfer,
                    editable,
                    true,
                )
            });
        let backend = match feature {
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
        Some(Self {
            workflow: feature,
            editable,
            supplied,
            serialized,
            as_supplied,
            enabled,
            build,
            transfer,
            backends: Choices::new(
                &[InferenceArtifactKind::Onnx, InferenceArtifactKind::TensorRt],
                backend,
            ),
            precisions: Choices::new(generated::DEPLOYMENT_PRECISION_VALUES, selected),
            sources: Choices::new(
                generated::CALIBRATION_SOURCE_VALUES,
                calibration.as_ref().map(|binding| binding.source.value),
            ),
            calibration,
        })
    }

    // Rebuild from the current draft at delivery. A queued field edit may
    // outlive a precision switch, a source change, or a model replacement.
    fn admits(&self, message: &Message) -> bool {
        let source = self
            .calibration
            .as_ref()
            .map(|binding| binding.source.value);
        let configurable = self.build.is_some() && !self.as_supplied && !self.serialized;
        match *message {
            Message::Enabled(value) => self.enabled.is_some() || (!value && self.supplied),
            Message::Backend(kind) => {
                configurable
                    && Self::supports_backend(self.workflow)
                    && self.backends.iter().any(|option| option.kind == kind)
            }
            Message::Precision(_) => self.build.is_some() && !self.serialized,
            Message::Batch(_) => configurable,
            Message::Maximum(_) => configurable && source.is_none(),
            Message::Source(next) => {
                source.is_some()
                    && (next != CalibrationSource::TrainingSplit
                        || self.workflow == FeatureId::Train)
            }
            Message::Transfer(_) => self.transfer.is_some(),
            Message::Path(_) | Message::Browse(_) => {
                source.is_some_and(|source| source != CalibrationSource::TrainingSplit)
            }
            Message::Limit(_) => {
                source.is_some_and(|source| source != CalibrationSource::NormalizedArray)
            }
        }
    }

    pub(crate) const fn supports(page: FeatureId) -> bool {
        generated::DeploymentBuildBinding::supports(page)
    }
    pub(crate) const fn supports_enabled(page: FeatureId) -> bool {
        generated::DeploymentEnabledBinding::supports(page)
    }
    pub(crate) const fn supports_backend(page: FeatureId) -> bool {
        matches!(page, FeatureId::Validate | FeatureId::Predict)
    }
    pub(crate) const fn supports_precision(page: FeatureId) -> bool {
        Self::supports(page)
    }
    pub(crate) const fn supports_batch(page: FeatureId) -> bool {
        Self::supports(page)
    }
    pub(crate) const fn supports_maximum(page: FeatureId) -> bool {
        Self::supports(page)
    }
    pub(crate) const fn supports_limit(page: FeatureId) -> bool {
        generated::CalibrationBinding::supports(page)
    }
    pub(crate) const fn supports_path(page: FeatureId) -> bool {
        generated::CalibrationBinding::supports(page)
    }
    pub(crate) const fn supports_browse(page: FeatureId) -> bool {
        generated::CalibrationBinding::supports(page)
    }
    pub(crate) const fn supports_source(page: FeatureId) -> bool {
        generated::CalibrationBinding::supports(page)
    }
}

pub fn view<'a>(
    feature: FeatureId,
    settings: &SettingsModel,
    editable: bool,
) -> Element<'a, Message> {
    let Some(draft) = settings.draft.as_ref() else {
        return column![].into();
    };
    let Some(deployment) = Deployment::project(feature, draft, editable) else {
        return column![].into();
    };
    use crate::studio::deployment::{self, Action};
    deployment::view(&deployment::State::default(), &deployment).map(move |action| match action {
        Action::DeploymentEnabled(value) => Message::Enabled(value),
        Action::DeploymentBackend(kind) => Message::Backend(kind),
        Action::DeploymentPrecision(precision) => Message::Precision(precision),
        Action::DeploymentBatch(value) => Message::Batch(value),
        Action::DeploymentMaximum(value) => Message::Maximum(value),
        Action::DeploymentLimit(value) => Message::Limit(value),
        Action::DeploymentSource(source) => Message::Source(source),
        Action::OptionsChoose(origin, value) => {
            debug_assert_eq!(origin, feature);
            Message::Transfer(value)
        }
        Action::DeploymentPath(path) => Message::Path(path),
        Action::DeploymentBrowse(id) => Message::Browse(id),
    })
}

pub fn update(
    feature: FeatureId,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<EditSchedule, String> {
    let draft = settings.draft.as_ref().ok_or("Settings unavailable")?;
    let owner = Deployment::project(feature, draft, true).ok_or("Deployment unavailable")?;
    if !owner.admits(&message) {
        return Err("Deployment setting is no longer available".into());
    }
    let build = || owner.build.as_ref().ok_or("Deployment unavailable");
    let calibration = || owner.calibration.as_ref().ok_or("Calibration unavailable");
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
                // This edit creates calibration, so the current controls do not
                // yet carry a binding for its initial source.
                Some(
                    generated::calibration_binding(feature, draft)
                        .ok_or("Calibration unavailable")?
                        .source
                        .edit,
                )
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
    fn calibration_controls_follow_the_current_precision_and_source() {
        let feature = FeatureId::Train;
        let mut settings = crate::view::settings::installed_settings_model();
        update(feature, &mut settings, Message::Enabled(true)).unwrap();
        update(
            feature,
            &mut settings,
            Message::Precision(DeploymentPrecision::MixedInt8Float16),
        )
        .unwrap();
        let before = settings.draft.clone();
        assert!(update(feature, &mut settings, Message::Path("stale".into())).is_err());
        assert!(update(feature, &mut settings, Message::Maximum(32)).is_err());
        assert_eq!(before, settings.draft);
        update(
            feature,
            &mut settings,
            Message::Source(CalibrationSource::NormalizedArray),
        )
        .unwrap();
        let before = settings.draft.clone();
        assert!(update(feature, &mut settings, Message::Limit(15)).is_err());
        assert!(
            update(
                feature,
                &mut settings,
                Message::Transfer(generated::SourceTransfer::H2d)
            )
            .is_err()
        );
        assert_eq!(before, settings.draft);
    }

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
            crate::app::model_selection::select_artifact(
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
