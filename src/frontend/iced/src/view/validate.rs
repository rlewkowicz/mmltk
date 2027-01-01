use crate::generated::{FeatureId, ValidationImageMetadata, settings_access::ValidateDraft};
use crate::studio::{
    validate, validation_detail, validation_settings, validation_workspace, workflow_setup,
};
/// Presents validation metric tables and artifact provenance.
pub mod results;
/// Handles sample atlas interaction, detail navigation and layer controls.
pub mod samples;
// CLEANUP-IGNORE: Validate declares the concrete dependencies required by its independent Iced component.
use crate::fluent_theme::Element;
use crate::message::Message as AppMessage;
use crate::presentation_surface::Surface;
use crate::view_model::ApplicationModel;

/// Routes validation setup, execution and result inspection events.
#[derive(Debug, Clone)]
pub enum Message {
    /// Edit artifact deployment or select calibration input.
    Deployment(
        /// Deployment control action scoped to validation.
        crate::view::shared::deployment::Message,
    ),
    /// Change validation GPU or precision settings.
    Gpu(
        /// Shared device input interpreted by the validation editor.
        crate::view::workflow::gpu::Message,
    ),
    /// Change output naming or open the destination picker.
    Output(
        /// Output control interaction for the validation run.
        crate::view::workflow::output::Message,
    ),
    /// Interact with validation dataset selection.
    Input(
        /// Input card action carrying the dataset dialog target.
        validate::Action,
    ),
    /// Request validation using the selected model and data.
    StartRequested,
    /// Request cancellation of the current validation operation.
    StopRequested,
    /// Apply edits from the validation parameter form.
    Settings(
        /// Bound validation setting and requested edit cadence.
        validation_settings::Action,
    ),
    /// Interact with the atlas or displayed sample.
    Samples(
        /// Image selection, layer or detail viewer action.
        samples::Message,
    ),
}

/// Identifies application work remaining after handling a validation message.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Dispatch sample work that could not be completed locally.
    Sample(
        /// Sample action forwarded after resolving local state and atlas identity.
        samples::Message,
    ),
    /// Submit the configured validation operation.
    StartRequested,
    /// Stop active validation work.
    StopRequested,
    // CLEANUP-IGNORE: Validate retains its local dialog outcome and workflow-bound child component ownership.
    /// Open a validation dataset, deployment or output picker.
    DialogRequested(
        /// Stable settings identity for the requested validation dialog.
        u64,
    ),
    // CLEANUP-IGNORE: Validate's local settings outcome precedes its distinct model-card outcomes.
    /// Persist a successful validation configuration edit.
    SettingsEdited(
        /// Schedule returned by validation settings admission.
        crate::view::settings::EditSchedule,
    ),
}

/// Presents the effective validation source and its file picker state.
pub(crate) struct ValidationInput<'a> {
    /// Whether the compiled path override is empty and training supplies the split.
    pub(crate) training_split: bool,
    /// Stable field ID for the validation dataset picker.
    pub(crate) field: u64,
    /// Override path or installed training split, empty when unresolved.
    pub(crate) path: &'a str,
    /// Whether a file dialog is registered for this input.
    pub(crate) known: bool,
    /// Whether the registered validation input dialog can currently open.
    pub(crate) available: bool,
}

impl crate::studio::Page for ValidationInput<'_> {
    /// Bind dataset browsing controls to Validate.
    const FEATURE: FeatureId = FeatureId::Validate;
}

/// Retains validation setup and sample viewing state.
pub struct Component {
    /// Stored positions for the validation workflow panes.
    scroll: crate::view::workflow::EditorScroll,
    /// Model selector scoped to validation.
    pub(super) model_card: crate::view::workflow::model_card::Component,
    /// Viewer state for local labels, fit and atlas interaction.
    samples: samples::Component,
    /// Transport binding for validation image input.
    pub(crate) input: crate::workspace_input::Binding,
}

impl Default for Component {
    /// Initialize a Validate model card and fresh viewer state.
    fn default() -> Self {
        Self {
            scroll: Default::default(),
            samples: Default::default(),
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                // CLEANUP-IGNORE: Validate binds the child owner to its generated feature.
                FeatureId::Validate,
            ),
        }
    }
}

impl Component {
    /// Capture the current sample overlay and label choices for validation start.
    pub fn capture_preview(
        &self,
        snapshot: Option<&crate::generated::ValidationSnapshot>,
        display: crate::generated::ValidationDisplaySettings,
    ) -> crate::generated::ValidationRunPreview {
        self.samples.capture_preview(snapshot, display)
    }
    // CLEANUP-IGNORE: Validate owns this local view entry point.
    /// Compose validation controls, measurements and paired atlas or detail imagery for the
    /// available space.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
        body_height: f32,
    ) -> Element<'a, AppMessage> {
        let page = |message| AppMessage::Workspace(crate::view::router::Message::Validate(message));
        let settings_edit_available =
            settings.draft.is_some() && model.workflow_settings_edit_available(FeatureId::Validate);
        let draft = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.validate);
        let dataset_field =
            crate::generated::constraint_workflowsvalidaterequestcompiledpath().stable_field_id;
        let dataset_override = draft.map_or("", |value| value.request.compiledpath.as_str());
        let source_path = if dataset_override.is_empty() {
            model
                .settings_snapshot
                .as_ref()
                .map_or("", |snapshot| snapshot.validationsource.as_str())
        } else {
            dataset_override
        };
        let dialog = model
            .workflow
            .dialogs(FeatureId::Validate)
            .find(|fact| fact.stable_field_id == dataset_field);
        let source = ValidationInput {
            field: dataset_field,
            training_split: dataset_override.is_empty(),
            path: source_path,
            known: dialog.is_some(),
            available: dialog
                .is_some_and(|fact| model.file_dialog_open_available(fact, FeatureId::Validate)),
        };
        let progress = crate::view::workflow::progress::compute(
            model
                .workflow
                .validation
                .as_ref()
                .map(|snapshot| &snapshot.operation)
                .filter(|operation| {
                    operation.active
                        || operation.terminal.outcome
                            != crate::generated::ComputeOperationOutcome::Succeeded
                }),
        );
        let setup = workflow_setup::view(
            self.model_card.view(self.model_card.state(model, settings)),
            None,
            validate::view(&validate::State::default(), &source, progress)
                .map(Message::Input)
                .map(page),
            crate::view::shared::deployment::view(
                FeatureId::Validate,
                settings,
                settings_edit_available,
            )
            .map(Message::Deployment)
            .map(page),
            None,
        );
        let center = crate::view::workflow::Composition::new(FeatureId::Validate, width)
            .center_width()
            - 2.0 * crate::view::workflow::work_padding();
        let paired = surface.and_then(crate::presentation_surface::drawable_validation);
        let samples = paired.as_ref().map(|(_, content)| {
            content
                .metadata
                .samples
                .iter()
                .filter(|sample| sample.available)
                .count()
        });
        let atlas = self
            .samples
            .atlas(paired.clone(), settings, self.input.clone(), model)
            .map(Message::Samples);
        let detail = paired.filter(|(_, content)| content.metadata.detail);
        let base = validation_workspace::view(
            center,
            body_height,
            ValidationImageMetadata::ATLAS_UNIT_WIDTH as f32,
            ValidationImageMetadata::ATLAS_UNIT_HEIGHT as f32,
            samples.is_some(),
            samples.unwrap_or_default(),
            detail.is_some(),
            results::view(model),
            atlas,
            self.samples.controls(model).map(Message::Samples),
        );
        let workspace = if let Some((surface, content)) = detail {
            let image = self
                .samples
                .detail(surface, content, model, settings, self.input.clone())
                .map(Message::Samples);
            validation_detail::view(base, Some(image))
        } else {
            base
        };
        let input = ValidateDraft::optional(
            settings.draft.as_ref(),
            settings_edit_available,
            settings.scope(),
        );
        let advanced = validation_settings::view(
            &validation_settings::State::default(),
            &input,
            crate::view::workflow::fields::execution_facts(
                FeatureId::Validate,
                false,
                model,
                settings,
            ),
        )
        .map(Message::Settings);
        let output_card = crate::view::workflow::output::view(
            FeatureId::Validate,
            model,
            settings,
            model
                .workflow
                .validation
                .as_ref()
                .map(|snapshot| &snapshot.operation.output),
        )
        .map(Message::Output);
        crate::view::workflow::Run {
            setup,
            workspace,
            advanced,
            output: output_card,
            summary: None,
            tools: None,
            feature: FeatureId::Validate,
            start: Message::StartRequested,
            stop: Message::StopRequested,
            gpu: Message::Gpu,
        }
        .render(model, settings, page, width, &self.scroll)
    }

    // CLEANUP-OFF: Page-local message dispatch uses distinct types and feature identity; GPU editing already belongs to the shared gpu component.
    /// Apply eligible settings edits and local viewer changes, returning remaining actions or edit
    /// errors.
    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                FeatureId::Validate,
                settings,
                message,
            )?),
            // CLEANUP-ON
            Message::Output(crate::view::workflow::output::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Output(crate::view::workflow::output::Message::Auto(value)) => {
                Outcome::SettingsEdited(crate::view::workflow::output::automatic(
                    settings,
                    FeatureId::Validate,
                    value,
                )?)
            }
            Message::Settings(validation_settings::Action::Edit(cadence, edit)) => {
                Outcome::SettingsEdited(settings.edit_bound_fields(
                    FeatureId::Validate,
                    cadence,
                    vec![edit?],
                )?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::StopRequested => Outcome::StopRequested,
            // CLEANUP-IGNORE: Validate maps its dialog identity before the distinct model-card child outcome.
            Message::Input(validate::Action::DataBrowse(id)) => Outcome::DialogRequested(id),
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => Outcome::SettingsEdited(
                crate::view::shared::deployment::update(FeatureId::Validate, settings, message)?,
            ),
            Message::Samples(message) => {
                let Some(message) = self.samples.update(message) else {
                    return Ok(None);
                };
                Outcome::Sample(message)
            }
        };
        Ok(Some(outcome))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn confidence_edits_keep_exact_values_and_use_the_shared_debounce() {
        use crate::view::settings::{self, Message::DebounceElapsed};
        let model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(model.settings_snapshot.as_ref().unwrap());
        settings.prepare_workspace_edits(&model, Some(FeatureId::Validate));
        let mut component = Component::default();
        let mut previous = None;
        for value in [0.0, 1.0, 0.437] {
            use crate::generated::settings_access::field_workflows::field_validate::field_display::field_confidence_threshold;
            let draft =
                ValidateDraft::new(settings.draft.as_ref().unwrap(), true, settings.scope());
            let change = draft.bind(field_confidence_threshold::FIELD).edit(value);
            let Some(Outcome::SettingsEdited(crate::view::settings::EditSchedule::Debounce(
                generation,
            ))) = component
                .update(
                    &mut settings,
                    Message::Settings(validation_settings::Action::Edit(
                        settings::EditCadence::Debounced,
                        change,
                    )),
                )
                .unwrap()
            else {
                panic!("shared debounce");
            };
            if let Some(stale) = previous {
                assert!(
                    settings::update(&mut settings, DebounceElapsed(stale))
                        .unwrap()
                        .is_none()
                );
            }
            assert_eq!(settings.debounce.pending(), Some((generation, 450)));
            previous = Some(generation);
            assert_eq!(
                settings
                    .draft
                    .as_ref()
                    .unwrap()
                    .workflows
                    .validate
                    .display
                    .confidencethreshold,
                value
            );
        }
        let elapsed = DebounceElapsed(previous.unwrap());
        assert!(matches!(
            settings::update(&mut settings, elapsed.clone()).unwrap(),
            Some(settings::Outcome::DebounceElapsed)
        ));
        assert!(settings::update(&mut settings, elapsed).unwrap().is_none());
        assert_eq!(settings.take_request([true; 3]).unwrap().updates.len(), 1);
    }

    #[test]
    fn labels_and_fit_are_local_while_sample_selection_keeps_displayed_identity() {
        let mut component = Component::default();
        let mut settings = crate::view::settings::SettingsModel::default();
        for message in [
            samples::Message::Labels(true, false),
            samples::Message::Labels(false, true),
            samples::Message::Fit,
        ] {
            assert!(
                component
                    .update(&mut settings, Message::Samples(message))
                    .unwrap()
                    .is_none()
            );
        }
        let identity = crate::generated::ValidationSampleIdentity {
            generation: 7,
            datasetindex: 42,
        };
        assert!(
            matches!(component.update(&mut settings, Message::Samples(samples::Message::Select(identity.clone()))).unwrap(),
            Some(Outcome::Sample(samples::Message::Select(actual))) if actual == identity)
        );
    }

    #[test]
    fn validation_start_is_a_domain_outcome() {
        assert!(matches!(
            Component::default().update(
                &mut crate::view::settings::SettingsModel::default(),
                Message::StartRequested
            ),
            Ok(Some(Outcome::StartRequested))
        ));
    }
}
