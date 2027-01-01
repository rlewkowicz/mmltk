use crate::fluent_theme::Element;
use crate::generated::{FeatureId, settings_access::ExportDraft};
use crate::message::Message as AppMessage;
use crate::presentation_surface::Surface;
use crate::studio::{export, packaging, workflow_setup};
use crate::view_model::ApplicationModel;

/// Controls model conversion and artifact packaging for Export.
#[derive(Debug, Clone)]
pub enum Message {
    /// Change deployment settings or choose a calibration input.
    Deployment(
        /// Shared deployment event bound to Export.
        crate::view::shared::deployment::Message,
    ),
    /// Edit graphics execution settings for conversion.
    Gpu(
        /// Device selection forwarded to the workflow GPU editor.
        crate::view::workflow::gpu::Message,
    ),
    /// Choose the destination of generated artifacts.
    Output(
        /// Automatic path choice or registered browse target.
        crate::view::workflow::output::Message,
    ),
    /// Submit the configured conversion for execution.
    StartRequested,
    /// Request cancellation of an active conversion.
    StopRequested,
    /// Edit output format through the compiled template.
    Formats(
        /// Bound format change with its requested submission cadence.
        export::Action,
    ),
    /// Change how exported artifacts are packaged.
    Packaging(
        /// Bound packaging edit resolved against Export fields.
        packaging::Action,
    ),
    /// Absorb workspace events that require no export action.
    Workspace,
}

/// Application work remaining after the export editor handles input.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Launch conversion through the application’s admission checks.
    StartRequested,
    /// Forward cancellation to the active export operation.
    StopRequested,
    /// Open a path picker for deployment or output.
    DialogRequested(
        /// Stable identity of the requested settings field.
        u64,
    ),
    /// Schedule submission of changed export preferences.
    SettingsEdited(
        /// Persistence timing selected by the originating control.
        crate::view::settings::EditSchedule,
    ),
}

/// Owns export panel interaction across settings refreshes.
pub struct Component {
    /// Retained position of the export editor’s scrollable.
    scroll: crate::view::workflow::EditorScroll,
    /// Model chooser bound to the Export feature.
    pub(super) model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    /// Initialize the export-specific chooser and default scroll state.
    fn default() -> Self {
        Self {
            scroll: Default::default(),
            // CLEANUP-IGNORE: Export's feature binding adjoins the common page view signature.
            model_card: crate::view::workflow::model_card::Component::new(FeatureId::Export),
        }
    }
}

impl Component {
    /// Compose conversion, deployment, packaging and output controls around the workspace.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, AppMessage> {
        let page = |message| AppMessage::Workspace(crate::view::router::Message::Export(message));
        let settings_edit_available = settings.draft.is_some() && model.settings_edit_available();
        let draft = ExportDraft::optional(
            settings.draft.as_ref(),
            settings_edit_available,
            settings.scope(),
        );
        let setup = workflow_setup::view(
            self.model_card.view(self.model_card.state(model, settings)),
            None,
            export::view(
                &export::State::default(),
                &draft,
                crate::view::workflow::progress::compute(model.workflow.export.as_ref()),
            )
            .map(Message::Formats)
            .map(page),
            crate::view::shared::deployment::view(
                FeatureId::Export,
                settings,
                settings_edit_available,
            )
            .map(Message::Deployment)
            .map(page),
            None,
        );
        let workspace = crate::view::workflow::workspace(
            surface,
            crate::presentation_surface::labels::Source::Hidden,
            settings,
            FeatureId::Export,
            width,
            |_| Message::Workspace,
            crate::workspace_input::Binding::default(),
            false,
        );
        let advanced =
            packaging::view(&packaging::State::default(), &draft).map(Message::Packaging);
        let output_card = crate::view::workflow::output::view(
            FeatureId::Export,
            model,
            settings,
            model
                .workflow
                .export
                .as_ref()
                .map(|operation| &operation.output),
        )
        .map(Message::Output);
        crate::view::workflow::Run {
            setup,
            workspace,
            advanced,
            output: output_card,
            summary: None,
            tools: None,
            // CLEANUP-IGNORE: Export identifies its typed Run bindings. The match extends into the independent reducer signature.
            feature: FeatureId::Export,
            // CLEANUP-IGNORE: These constructors belong to Export's Message enum. Run owns admission, GPU and composition.
            start: Message::StartRequested,
            stop: Message::StopRequested,
            gpu: Message::Gpu,
        }
        .render(model, settings, page, width, &self.scroll)
    }

    /// Apply typed settings edits or return an application request, propagating validation
    /// failures.
    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                // CLEANUP-IGNORE: Page-specific GPU/output Message arms delegate editing to shared components using Export's native identity.
                FeatureId::Export,
                settings,
                message,
            )?),
            Message::Output(crate::view::workflow::output::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Output(crate::view::workflow::output::Message::Auto(value)) => {
                Outcome::SettingsEdited(crate::view::workflow::output::automatic(
                    settings,
                    FeatureId::Export,
                    value,
                )?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::StopRequested => Outcome::StopRequested,
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => Outcome::SettingsEdited(
                crate::view::shared::deployment::update(FeatureId::Export, settings, message)?,
            ),
            Message::Formats(export::Action::Edit(cadence, edit))
            | Message::Packaging(packaging::Action::Edit(cadence, edit)) => {
                Outcome::SettingsEdited(settings.edit_bound_fields(
                    FeatureId::Export,
                    cadence,
                    vec![edit?],
                )?)
            }
            Message::Workspace => return Ok(None),
        };
        Ok(Some(outcome))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn export_dialog_retains_generated_identity() {
        let id = crate::generated::constraint_workflowsexportstateoutputdirectory().stable_field_id;
        assert!(matches!(
            Component::default().update(&mut crate::view::settings::SettingsModel::default(), Message::Output(crate::view::workflow::output::Message::Browse(id))
            ),
            Ok(Some(Outcome::DialogRequested(value))) if value == id
        ));
    }
}

#[cfg(test)]
mod format_tests {
    use super::*;
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support::{accepted_model_for, bootstrapped};

    #[test]
    fn format_controls_preserve_prepared_weights_and_reject_an_empty_run() {
        let mut settings = installed_settings_model();
        let mut component = Component::default();
        let mut model = bootstrapped();
        settings.prepare_workspace_edits(&model, Some(FeatureId::Export));
        let initial = settings.draft.as_ref().unwrap();
        assert!(initial.workflows.exportstate.exportonnx);
        assert!(initial.workflows.exportstate.buildtensorrt);
        model.model_snapshot = Some(accepted_model_for(&model, initial, FeatureId::Export));
        let selected = model.model_snapshot.clone();
        for onnx in [false, true] {
            for engine in [false, true] {
                use crate::generated::settings_access::field_workflows::field_export_state as fields;
                let draft =
                    ExportDraft::new(settings.draft.as_ref().unwrap(), true, settings.scope());
                for edit in [
                    draft.bind(fields::field_export_onnx::FIELD).edit(onnx),
                    draft.bind(fields::field_build_tensorrt::FIELD).edit(engine),
                ] {
                    component
                        .update(
                            &mut settings,
                            Message::Formats(export::Action::Edit(
                                crate::view::settings::EditCadence::Debounced,
                                edit,
                            )),
                        )
                        .unwrap();
                }
                let draft = settings.draft.as_ref().unwrap();
                assert!(model.model_selection_matches(draft, FeatureId::Export));
                assert_eq!(model.model_snapshot, selected);
                if !onnx && !engine {
                    assert!(!model.compute_start_available(draft, FeatureId::Export));
                    assert!(!model.model_selection_available(draft, FeatureId::Export));
                }
            }
        }
    }
}
