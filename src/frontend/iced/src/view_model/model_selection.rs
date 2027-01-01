use super::*;
#[cfg(test)]
use crate::generated::SettingsFieldValue;
use crate::generated::{ModelApplicationEvent, ModelApplicationReply};
use crate::generated::{
    ModelArtifactDialogFact, ModelArtifactInputKind, ModelSelectionCompatibility,
};

/// Associates generated workflow fields with the effective model selection.
#[derive(Clone)]
pub(crate) struct ModelSettingsProjection {
    /// Identifies the concrete settings destination for this workflow.
    pub(crate) fields: &'static ModelArtifactDialogFact,
    /// Holds the projected key, device and artifact used for compatibility checks.
    pub(crate) selection: crate::generated::ModelSettingsProjection,
}

#[cfg(test)]
fn compatibility_for_dialog(
    dialog: &ModelArtifactDialogFact,
) -> Option<&'static crate::generated::ModelSelectionCompatibility> {
    crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
        .iter()
        .find(|row| {
            row.workflow == dialog.target.workflow
                && row.input == dialog.target.input
                && row.artifactfieldpath == dialog.field_path
        })
}

/// Project the model choice and field metadata when supported by this workflow.
pub(crate) fn model_settings_projection(
    settings: &GuiSettingsState,
    workflow: FeatureId,
) -> Option<ModelSettingsProjection> {
    let selection = crate::generated::project_model_settings(settings, workflow)?;
    let fields = crate::generated::MODEL_ARTIFACT_DIALOGS
        .iter()
        .find(|dialog| dialog.target.workflow == workflow)?;
    Some(ModelSettingsProjection { fields, selection })
}

/// Iterate only compatibility rows belonging to the requested workflow.
fn compatibility(
    workflow: FeatureId,
) -> impl Clone + Iterator<Item = &'static ModelSelectionCompatibility> {
    crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
        .iter()
        .filter(move |row| row.workflow == workflow)
}

/// Check whether a catalog row admits the chosen model source.
fn source_allowed(row: &ModelSelectionCompatibility, source: ModelSelectionSource) -> bool {
    match source {
        ModelSelectionSource::Canonical => row.canonicalallowed,
        ModelSelectionSource::Custom => row.customallowed,
    }
}

/// Match a custom path against supported case-insensitive suffixes or explain the rejection.
fn artifact_row(
    workflow: FeatureId,
    path: &str,
) -> Result<&'static ModelSelectionCompatibility, String> {
    compatibility(workflow)
        .find(|row| {
            row.customallowed
                && row.dialogpattern.split_whitespace().any(|pattern| {
                    pattern.strip_prefix('*').is_some_and(|suffix| {
                        path.get(path.len().saturating_sub(suffix.len())..)
                            .is_some_and(|ending| ending.eq_ignore_ascii_case(suffix))
                    })
                })
        })
        .ok_or_else(|| "The selected file extension is not supported by this workflow.".to_owned())
}

/// Find the generated picker for a workflow and input kind or report missing metadata.
fn dialog_for_row(
    row: &ModelSelectionCompatibility,
) -> Result<&'static ModelArtifactDialogFact, String> {
    crate::generated::MODEL_ARTIFACT_DIALOGS
        .iter()
        .find(|dialog| dialog.target.workflow == row.workflow && dialog.target.input == row.input)
        .ok_or_else(|| "Generated model artifact dialog is unavailable.".to_owned())
}

/// Resolve a custom artifact path to its workflow-specific picker definition.
pub(crate) fn model_artifact_dialog(
    workflow: FeatureId,
    path: &str,
) -> Result<&'static ModelArtifactDialogFact, String> {
    dialog_for_row(artifact_row(workflow, path)?)
}

impl ModelSettingsProjection {
    /// Prefer the current input kind and fall back to the first row permitting this source.
    fn compatible_row(
        &self,
        source: ModelSelectionSource,
    ) -> Option<&'static ModelSelectionCompatibility> {
        let workflow = self.fields.target.workflow;
        let mut choices = compatibility(workflow).filter(|row| source_allowed(row, source));
        choices
            .clone()
            .find(|row| row.input == self.selection.key.input)
            .or_else(|| choices.next())
    }

    /// Resolve an allowed preset input kind or report a missing compatible row.
    pub(crate) fn canonical_input(&self) -> Result<ModelArtifactInputKind, String> {
        self.compatible_row(ModelSelectionSource::Canonical)
            .map(|row| row.input)
            .ok_or_else(|| "Generated catalog has no compatible input for this source.".to_owned())
    }

    /// Find the picker for a compatible custom input or return a diagnostic.
    pub(crate) fn custom_dialog(&self) -> Result<&'static ModelArtifactDialogFact, String> {
        let row = self
            .compatible_row(ModelSelectionSource::Custom)
            .ok_or_else(|| {
                "Generated catalog has no custom row for the current model input.".to_owned()
            })?;
        dialog_for_row(row)
    }

    /// Require a compatible selection and a nonempty path for custom models.
    pub(super) fn can_prepare(&self) -> bool {
        self.selection.compatible
            && (self.selection.key.source == ModelSelectionSource::Canonical
                || !self.selection.artifact.is_empty())
    }

    /// Check whether a native selection satisfies the effective projected choice.
    pub(crate) fn matches(&self, selection: &ModelSelection) -> bool {
        matches_selection(&self.selection, selection)
    }
}

/// Compare key and inspection device, also requiring path equality for custom artifacts.
fn matches_selection(
    projected: &crate::generated::ModelSettingsProjection,
    selection: &ModelSelection,
) -> bool {
    selection.key == projected.key
        && selection.inspectiondevice == projected.inspectiondevice
        && (projected.key.source == ModelSelectionSource::Canonical
            || selection.artifact == projected.artifact)
}

/// Combines a workflow's model settings with borrowed preparation and inspection state.
pub struct ModelSelectionState<'a> {
    /// Identifies the feature consuming the selected weights.
    pub workflow: FeatureId,
    /// Carries the projected catalog key when settings can be resolved.
    pub preset: Option<String>,
    /// Provides an authoritative task when admission has determined it.
    pub admitted_task: Option<crate::generated::ModelTask>,
    /// Selects preset or custom artifact presentation.
    pub source: ModelSelectionSource,
    /// Owns the file path projected from workflow settings.
    pub artifact: String,
    /// Borrows relevant preparation state while excluding unrelated accepted results.
    pub model: Option<&'a ModelUiState>,
    /// Supplies optional inspection state that takes precedence over preparation display.
    pub inspection: Option<&'a super::CheckpointCapability>,
    /// Allows editing the selection through workflow controls.
    pub settings_enabled: bool,
    /// Indicates whether the workflow can submit a preparation request.
    pub prepare_enabled: bool,
    /// Indicates whether a running preparation can be withdrawn.
    pub stop_enabled: bool,
}

impl<'a> ModelSelectionState<'a> {
    /// Project the current choice and filter out accepted results that no longer match settings.
    pub fn from_settings(
        workflow: FeatureId,
        settings: Option<&crate::generated::GuiSettingsState>,
        model: Option<&'a ModelUiState>,
        settings_enabled: bool,
        prepare_enabled: bool,
        stop_enabled: bool,
    ) -> Self {
        let projection =
            settings.and_then(|settings| model_settings_projection(settings, workflow));
        let model = model.filter(|model| {
            model.active
                || model.terminal.outcome != crate::generated::ModelSelectionOutcome::Accepted
                || projection
                    .as_ref()
                    .is_some_and(|projection| projection.matches(&model.selection))
        });
        let (source, preset, artifact) = match projection {
            Some(value) => {
                let selection = value.selection;
                (
                    selection.key.source,
                    Some(selection.key.preset),
                    selection.artifact,
                )
            }
            None => (ModelSelectionSource::Canonical, None, String::new()),
        };
        Self {
            workflow,
            preset,
            admitted_task: None,
            source,
            artifact,
            model,
            inspection: None,
            settings_enabled,
            prepare_enabled,
            stop_enabled,
        }
    }
}

impl ApplicationModel {
    /// Capture the installed settings revision and requested selection for future reply checks.
    pub fn model_selection_receipt(
        &self,
        workflow: FeatureId,
        settings: &GuiSettingsState,
    ) -> Option<ModelSelectionReceipt> {
        Some(ModelSelectionReceipt {
            workflow,
            settings_revision: self.settings_snapshot.as_ref()?.revision,
            selection: crate::generated::project_model_settings(settings, workflow)?,
        })
    }

    /// Require an inactive accepted model that matches the current page projection.
    pub fn model_selection_matches(&self, settings: &GuiSettingsState, page: FeatureId) -> bool {
        let Some(selection) = self
            .model_snapshot
            .as_ref()
            .filter(|value| {
                !value.active && value.terminal.outcome == ModelSelectionOutcome::Accepted
            })
            .map(|value| &value.selection)
        else {
            return false;
        };
        model_settings_projection(settings, page)
            .is_some_and(|effective| effective.matches(selection))
    }
}

impl crate::generated::ModelApplicationProjection<UiError> for ApplicationModel {
    /// Merge the incoming model projection and report inconsistent state.
    fn project_model_snapshot(&mut self, value: ModelUiState) -> Result<(), UiError> {
        self.install_model_snapshot(value).map(|_| ())
    }

    /// Apply active progress without reviving a completed generation or merge a full update.
    fn project_model_event(&mut self, event: ModelApplicationEvent) -> Result<(), UiError> {
        match event {
            ModelApplicationEvent::ModelProgressChanged(value) => {
                if let Some(snapshot) = self.model_snapshot.as_mut() {
                    if value.active
                        && (value.generation > snapshot.generation
                            || (value.generation == snapshot.generation && snapshot.active))
                    {
                        snapshot.generation = value.generation;
                        snapshot.active = true;
                        snapshot.progress = value.progress;
                        snapshot.terminal = value.terminal;
                    }
                }
            }
            ModelApplicationEvent::ModelChanged(value) => {
                self.install_model_snapshot(value.snapshot)?;
            }
        }
        Ok(())
    }

    /// Check pending receipt identity and settle preparation against settings and model changes.
    fn project_model_reply(
        &mut self,
        correlation: u64,
        reply: ModelApplicationReply,
    ) -> Result<(), UiError> {
        match reply {
            ModelApplicationReply::Select(snapshot) => {
                let Some(PendingDetail::ModelSelect(receipt)) = self.pending_detail(correlation)
                else {
                    return Err(UiError::protocol(
                        "Model Select reply did not match its pending detail",
                    ));
                };
                let reply_generation = snapshot.generation;
                let inputs_changed = self.settings_snapshot.as_ref().map(|value| value.revision)
                    != Some(receipt.settings_revision)
                    || (snapshot.terminal.outcome == ModelSelectionOutcome::Accepted
                        && !matches_selection(&receipt.selection, &snapshot.selection));
                let stale_inputs = match self.install_model_snapshot(snapshot)? {
                    Observation::Stale => self
                        .model_snapshot
                        .as_ref()
                        .is_none_or(|installed| installed.generation != reply_generation),
                    Observation::Installed | Observation::Current => inputs_changed,
                };
                if stale_inputs {
                    self.report_admission_error(
                        ApplicationIntentEndpoint::ModelSelect,
                        UiError::invalid("Model selection is stale because its inputs changed."),
                    );
                }
            }
            ModelApplicationReply::Stop(snapshot) => {
                if !matches!(
                    self.pending_detail(correlation),
                    Some(PendingDetail::ModelStop)
                ) {
                    return Err(UiError::protocol(
                        "Model Stop reply did not match its pending detail",
                    ));
                }
                self.install_model_snapshot(snapshot)?;
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;

    fn write_field(settings: &mut GuiSettingsState, stable_id: u64, value: SettingsFieldValue) {
        crate::generated::apply_settings_field(settings, stable_id, value).unwrap();
    }

    #[test]
    fn scratch_preparation_and_receipts_retain_the_generated_mode_identity() {
        let mut model = bootstrapped();
        let mut settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        settings.workflows.train.modelsource = ModelSelectionSource::Canonical;
        let pretrained = accepted_model_for(&model, &settings, FeatureId::Train);
        model.model_snapshot = Some(pretrained.clone());
        let inputs = pending_start(&settings, FeatureId::Train).inputs;
        let receipt = model
            .model_selection_receipt(FeatureId::Train, &settings)
            .unwrap();
        settings.workflows.train.request.fromscratch = true;
        assert!(!inputs.matches(&settings));
        assert!(!model.model_selection_matches(&settings, FeatureId::Train));
        let scratch = accepted_model_for(&model, &settings, FeatureId::Train);
        assert_ne!(receipt.selection.key, scratch.selection.key);
        model.model_snapshot = Some(scratch);
        assert!(model.model_selection_matches(&settings, FeatureId::Train));
        settings.workflows.train.request.fromscratch = false;
        assert!(!model.model_selection_matches(&settings, FeatureId::Train));
        model.model_snapshot = Some(pretrained);
        assert!(model.model_selection_matches(&settings, FeatureId::Train));
        for dialog in crate::generated::MODEL_ARTIFACT_DIALOGS {
            assert_eq!(
                dialog.key_fields.fromscratch.is_some(),
                dialog.target.workflow == FeatureId::Train
            );
        }
    }

    #[test]
    fn exact_model_projection_rejects_none_and_covers_generated_rows() {
        let mut settings = bootstrapped()
            .settings_snapshot
            .expect("Settings snapshot")
            .settingsstate;
        settings.workflows.train.modelinput = ModelArtifactInputKind::None;
        assert!(
            !model_settings_projection(&settings, FeatureId::Train)
                .expect("Train selection")
                .can_prepare()
        );

        for dialog in crate::generated::MODEL_ARTIFACT_DIALOGS {
            let row = compatibility_for_dialog(dialog).unwrap();

            write_field(
                &mut settings,
                dialog.key_fields.input,
                SettingsFieldValue::ModelArtifactInputKind(row.input),
            );
            write_field(
                &mut settings,
                dialog.stable_field_id,
                SettingsFieldValue::String("/tmp/model".into()),
            );
            for (source, allowed) in [
                (ModelSelectionSource::Canonical, row.canonicalallowed),
                (ModelSelectionSource::Custom, row.customallowed),
            ] {
                write_field(
                    &mut settings,
                    dialog.key_fields.source,
                    SettingsFieldValue::ModelSelectionSource(source),
                );
                assert_eq!(
                    model_settings_projection(&settings, row.workflow)
                        .expect("generated model workflow")
                        .can_prepare(),
                    allowed
                );
            }
        }
    }

    #[test]
    fn descriptors_and_partial_drafts_keep_complete_keys_on_every_workflow() {
        let mut model = bootstrapped();
        let mut settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        for dialog in crate::generated::MODEL_ARTIFACT_DIALOGS {
            let row = compatibility_for_dialog(dialog).unwrap();

            write_field(
                &mut settings,
                dialog.key_fields.input,
                SettingsFieldValue::ModelArtifactInputKind(row.input),
            );
            write_field(
                &mut settings,
                dialog.key_fields.source,
                SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Custom),
            );
            write_field(
                &mut settings,
                dialog.stable_field_id,
                SettingsFieldValue::String("/tmp/custom-model".into()),
            );
            write_field(
                &mut settings,
                dialog.key_fields.classlayoutpath,
                SettingsFieldValue::String("/tmp/first.classes.json".into()),
            );
            let accepted = accepted_model_for(&model, &settings, row.workflow);
            assert_eq!(
                accepted.selection.key.classlayoutpath,
                "/tmp/first.classes.json"
            );
            model.model_snapshot = Some(accepted);
            assert!(model.model_selection_matches(&settings, row.workflow));
            write_field(
                &mut settings,
                dialog.key_fields.classlayoutpath,
                SettingsFieldValue::String("/tmp/second.classes.json".into()),
            );
            assert!(!model.model_selection_matches(&settings, row.workflow));
            if row.canonicalallowed {
                write_field(
                    &mut settings,
                    dialog.key_fields.source,
                    SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Canonical),
                );
                model.model_snapshot = Some(accepted_model_for(&model, &settings, row.workflow));
                write_field(
                    &mut settings,
                    dialog.stable_field_id,
                    SettingsFieldValue::String("/tmp/unused-custom-model".into()),
                );
                assert!(model.model_selection_matches(&settings, row.workflow));
            }
            write_field(
                &mut settings,
                dialog.key_fields.input,
                SettingsFieldValue::ModelArtifactInputKind(ModelArtifactInputKind::None),
            );
            let partial = model_settings_projection(&settings, row.workflow).unwrap();
            assert_eq!(partial.selection.key.input, ModelArtifactInputKind::None);
            assert_eq!(
                partial.selection.key.classlayoutpath,
                "/tmp/second.classes.json"
            );
            assert!(partial.selection.artifact.is_empty());
            assert!(!partial.can_prepare());
        }
        // Preserve a raw incomplete draft, including the existing signed cast.
        settings.workflows.train.request.resolution = -1;
        settings.workflows.train.request.presetname.clear();
        let partial = model_settings_projection(&settings, FeatureId::Train).unwrap();
        assert_eq!(partial.selection.key.resolution, u32::MAX);
        assert!(partial.selection.key.preset.is_empty());
        assert!(!partial.can_prepare());
    }

    #[test]
    fn device_only_edits_reprepare_tensorrt_but_keep_weights_and_onnx() {
        let mut model = bootstrapped();
        let mut settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        for dialog in crate::generated::MODEL_ARTIFACT_DIALOGS
            .iter()
            .filter(|dialog| {
                matches!(
                    dialog.target.workflow,
                    FeatureId::Validate | FeatureId::Predict
                )
            })
        {
            write_field(
                &mut settings,
                dialog.key_fields.source,
                SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Custom),
            );
            write_field(
                &mut settings,
                dialog.key_fields.input,
                SettingsFieldValue::ModelArtifactInputKind(dialog.target.input),
            );
            write_field(
                &mut settings,
                dialog.stable_field_id,
                SettingsFieldValue::String("/tmp/model".into()),
            );
            settings.workflows.validate.request.deviceid = 3;
            settings.workflows.predict.request.deviceid = 3;
            model.model_snapshot = Some(accepted_model_for(
                &model,
                &settings,
                dialog.target.workflow,
            ));
            assert!(model.model_selection_matches(&settings, dialog.target.workflow));
            let key = model.model_snapshot.as_ref().unwrap().selection.key.clone();
            settings.workflows.validate.request.deviceid = 7;
            settings.workflows.predict.request.deviceid = 7;
            assert_eq!(
                model.model_selection_matches(&settings, dialog.target.workflow),
                dialog.target.input != ModelArtifactInputKind::TensorRt
            );
            let expected = model_settings_projection(&settings, dialog.target.workflow).unwrap();
            assert_eq!(expected.selection.key, key);
            assert_eq!(
                expected.selection.inspectiondevice,
                (dialog.target.input == ModelArtifactInputKind::TensorRt).then_some(7)
            );
            model.model_snapshot = Some(accepted_model_for(
                &model,
                &settings,
                dialog.target.workflow,
            ));
            assert!(model.model_selection_matches(&settings, dialog.target.workflow));
        }
    }

    #[test]
    fn model_event_before_reply_and_stale_reply_keep_newest_selection() {
        let mut model = bootstrapped();
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .classlayoutpath = "/tmp/event.classes.json".into();
        let settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        let receipt = model
            .model_selection_receipt(FeatureId::Train, &settings)
            .unwrap();
        let correlation = model.begin_model_select_intent(receipt).unwrap();
        let accepted = accepted_model_for(&model, &settings, FeatureId::Train);
        let mut newer = accepted.clone();
        newer.generation += 1;
        model.reduce_event(ApplicationEvent::ModelModelChanged(
            crate::generated::ModelChanged {
                snapshot: newer.clone(),
            },
        ));
        assert!(model.model_selection_matches(&settings, FeatureId::Train));
        model.reduce_reply(correlation, Ok(ApplicationReply::ModelSelect(accepted)));
        assert_eq!(model.model_snapshot, Some(newer));
        assert!(model.model_selection_matches(&settings, FeatureId::Train));
        assert_eq!(
            model.notices.latest().unwrap().kind,
            UiErrorKind::InvalidIntent
        );
    }

    #[test]
    fn rejected_model_observation_preserves_native_failure() {
        let mut model = bootstrapped();
        let settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        let mut rejected = model.model_snapshot.clone().unwrap();
        rejected.generation += 1;
        rejected.terminal.outcome = ModelSelectionOutcome::Rejected;
        rejected.terminal.detail = "native model failure".into();
        model.reduce_event(ApplicationEvent::ModelModelChanged(
            crate::generated::ModelChanged {
                snapshot: rejected.clone(),
            },
        ));
        assert_eq!(model.model_snapshot, Some(rejected));
        assert!(!model.model_selection_matches(&settings, FeatureId::Train));
        assert_eq!(
            model.notices.latest().unwrap().detail,
            "native model failure"
        );
    }

    #[test]
    fn custom_artifact_change_and_catalog_normalization_invalidate_selection() {
        let mut model = bootstrapped();
        let mut settings = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .clone();
        let train = crate::generated::MODEL_ARTIFACT_DIALOGS
            .iter()
            .find(|dialog| dialog.target.workflow == FeatureId::Train)
            .unwrap();
        write_field(
            &mut settings,
            train.key_fields.source,
            SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Custom),
        );
        write_field(
            &mut settings,
            train.key_fields.input,
            SettingsFieldValue::ModelArtifactInputKind(train.target.input),
        );
        write_field(
            &mut settings,
            train.stable_field_id,
            SettingsFieldValue::String("/tmp/original.pt".into()),
        );
        let selected = accepted_model_for(&model, &settings, FeatureId::Train);
        model.reduce_event(ApplicationEvent::ModelModelChanged(
            crate::generated::ModelChanged { snapshot: selected },
        ));
        assert!(model.model_selection_matches(&settings, FeatureId::Train));
        write_field(
            &mut settings,
            train.stable_field_id,
            SettingsFieldValue::String("/tmp/replaced.pt".into()),
        );
        assert!(!model.model_selection_matches(&settings, FeatureId::Train));

        let validate = crate::generated::MODEL_ARTIFACT_DIALOGS
            .iter()
            .find(|dialog| {
                dialog.target.workflow == FeatureId::Validate
                    && dialog.target.input == ModelArtifactInputKind::Onnx
            })
            .unwrap();
        write_field(
            &mut settings,
            validate.key_fields.source,
            SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Custom),
        );
        write_field(
            &mut settings,
            validate.key_fields.input,
            SettingsFieldValue::ModelArtifactInputKind(validate.target.input),
        );
        write_field(
            &mut settings,
            validate.stable_field_id,
            SettingsFieldValue::String("/tmp/validate.onnx".into()),
        );
        let selected = accepted_model_for(&model, &settings, FeatureId::Validate);
        model.reduce_event(ApplicationEvent::ModelModelChanged(
            crate::generated::ModelChanged { snapshot: selected },
        ));
        assert!(model.model_selection_matches(&settings, FeatureId::Validate));
        let canonical = crate::generated::MODEL_ARTIFACT_DIALOGS
            .iter()
            .find(|dialog| {
                dialog.target.workflow == FeatureId::Validate
                    && dialog.target.input == ModelArtifactInputKind::Weights
            })
            .unwrap();
        write_field(
            &mut settings,
            canonical.key_fields.source,
            SettingsFieldValue::ModelSelectionSource(ModelSelectionSource::Canonical),
        );
        write_field(
            &mut settings,
            canonical.key_fields.input,
            SettingsFieldValue::ModelArtifactInputKind(canonical.target.input),
        );
        assert!(
            model_settings_projection(&settings, FeatureId::Validate)
                .unwrap()
                .can_prepare()
        );
        assert!(!model.model_selection_matches(&settings, FeatureId::Validate));
    }
}

impl ApplicationModel {
    /// Merge the model state and update notices unless the observation is stale.
    fn install_model_snapshot(&mut self, snapshot: ModelUiState) -> Result<Observation, UiError> {
        let observation = merge_model_snapshot(&mut self.model_snapshot, snapshot)?;
        if observation != Observation::Stale {
            self.observe_model();
        }
        Ok(observation)
    }
}

impl ApplicationModel {
    /// Report rejection detail under the workflow and generation that initiated selection.
    fn observe_model(&mut self) {
        if let Some(state) = &self.model_snapshot {
            self.notices.terminal(
                super::notices::Origin::Model(state.selection.key.workflow),
                0,
                state.generation,
                || {
                    (state.terminal.outcome == crate::generated::ModelSelectionOutcome::Rejected)
                        .then(|| super::notices::failure(state.terminal.detail.clone()))
                },
            );
        }
    }
}
