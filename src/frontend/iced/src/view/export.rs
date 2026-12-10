use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::view::shared::controls;
use crate::view_model::ApplicationModel;
use iced::widget::column;

#[derive(Debug, Clone)]
pub enum Message {
    Deployment(crate::view::shared::deployment::Message),
    Gpu(crate::view::workflow::gpu::Message),
    Output(crate::view::workflow::output::Message),
    StartRequested,
    StopRequested,
    Model(crate::view::workflow::model_card::Message),
    OnnxChanged(bool),
    TensorRtChanged(bool),
    Packaging,
    OpsetChanged(i32),
    SimplifyChanged(bool),
    Workspace(crate::view::workspace::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    StartRequested,
    StopRequested,
    DialogRequested(u64),
    SettingsEdited(crate::view::settings::EditSchedule),
    Model(crate::view::workflow::model_card::Outcome),
}

pub struct Component {
    packaging_open: bool,
    model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            packaging_open: false,
            model_card: crate::view::workflow::model_card::Component::new(
                crate::generated::FeatureId::Export,
            ),
        }
    }
}

impl Component {
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        let settings_edit_available = settings.draft.is_some() && model.settings_edit_available();
        let settings_settled = !settings.has_local_edits();
        let draft = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.exportstate);
        let build_tensorrt = draft.map_or_else(
            || crate::generated::default_workflowsexportstatebuildtensorrt().unwrap_or_default(),
            |value| value.buildtensorrt,
        );
        let operation = model.workflow.export.as_ref();
        let setup: Element<'a, Message> = column![
            self.model_card
                .view(crate::view::workflow::model_card::State::from_settings(
                    crate::generated::FeatureId::Export,
                    settings.draft.as_ref(),
                    model.model_snapshot.as_ref(),
                    settings_edit_available,
                    settings_settled
                        && settings.draft.as_ref().is_some_and(|draft| {
                            model.model_selection_available(
                                draft,
                                crate::generated::FeatureId::Export,
                            )
                        }),
                    model.model_stop_available(),
                ))
                .map(Message::Model),
            crate::view::shared::deployment::view(
                crate::generated::FeatureId::Export,
                settings,
                settings_edit_available
            )
            .map(Message::Deployment),
            crate::view::shared::identified(
                "export.card.formats",
                crate::view::shared::card(
                    "Output formats",
                    "",
                    column![
                        controls::grid(92.0, 2)
                            .push(
                                controls::toggle_cell(
                                    "ONNX",
                                    draft.map_or(true, |value| value.exportonnx),
                                    settings_edit_available,
                                    Message::OnnxChanged
                                )
                                .id("export.format.onnx")
                            )
                            .push(
                                controls::toggle_cell(
                                    "TensorRT",
                                    build_tensorrt,
                                    settings_edit_available,
                                    Message::TensorRtChanged
                                )
                                .id("export.format.tensorrt")
                            ),
                        crate::view::workflow::progress::compute(operation),
                    ]
                    .spacing(crate::view::workflow::FIELD_SPACING)
                )
            ),
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Export,
                model.primary_action_active(crate::generated::FeatureId::Export),
                settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| {
                        settings_settled
                            && model
                                .compute_start_available(draft, crate::generated::FeatureId::Export)
                    })
                    .then_some(Message::StartRequested),
                model
                    .compute_stop_available(crate::generated::FeatureId::Export)
                    .then_some(Message::StopRequested),
            ),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
        let workspace = crate::view::workflow::workspace(
            surface,
            crate::presentation_surface::labels::Source::Hidden,
            settings,
            settings_edit_available,
            crate::generated::FeatureId::Export,
            width,
            Message::Workspace,
            crate::workspace_input::Binding::default(),
        );
        let branch_advanced = column![
            crate::view::workflow::fields::number_i32(
                "ONNX opset",
                draft.map_or_else(
                    || {
                        crate::generated::default_workflowsexportstateopsetversion()
                            .unwrap_or_default()
                    },
                    |value| value.opsetversion,
                ),
                crate::generated::constraint_workflowsexportstateopsetversion(),
                settings_edit_available,
                Message::OpsetChanged,
            ),
            controls::toggle_cell(
                "Simplify ONNX",
                draft.map_or_else(
                    || {
                        crate::generated::default_workflowsexportstatesimplify().unwrap_or_default()
                    },
                    |value| value.simplify,
                ),
                settings_edit_available,
                Message::SimplifyChanged,
            )
            .id("export.simplify"),
        ]
        .spacing(crate::view::workflow::FIELD_SPACING);
        let advanced = column![
            controls::selected_cell(
                "export.packaging",
                "Advanced ONNX settings",
                self.packaging_open,
                Some(Message::Packaging)
            ),
            crate::view::shared::disclosure(
                "export.packaging.options",
                self.packaging_open,
                crate::view::shared::card("ONNX packaging", "", branch_advanced)
            ),
        ]
        .spacing(crate::view::workflow::FIELD_SPACING)
        .into();
        let output_card = crate::view::workflow::output::view(
            crate::generated::FeatureId::Export,
            model,
            settings,
            model
                .workflow
                .export
                .as_ref()
                .map(|operation| &operation.output),
        )
        .map(Message::Output);
        crate::view::workflow::Regions::new(
            crate::generated::FeatureId::Export,
            setup,
            workspace,
            advanced,
            None,
        )
        // CLEANUP-IGNORE: This match crosses the completed shared compositor call and the independent page reducer signature.
        .with_run_cards(model, settings, output_card, Message::Gpu)
        .render(width)
    }

    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        file_dialog: Option<&crate::generated::FileDialogSnapshot>,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Packaging => {
                self.packaging_open = !self.packaging_open;
                return Ok(None);
            }
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                // CLEANUP-IGNORE: Page-specific GPU/output Message arms delegate editing to shared components using Export's native identity.
                crate::generated::FeatureId::Export,
                settings,
                message,
            )?),
            Message::Output(crate::view::workflow::output::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Output(crate::view::workflow::output::Message::Auto(value)) => {
                Outcome::SettingsEdited(crate::view::workflow::output::automatic(
                    settings,
                    crate::generated::FeatureId::Export,
                    value,
                )?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::StopRequested => Outcome::StopRequested,
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => {
                Outcome::SettingsEdited(crate::view::shared::deployment::update(
                    crate::generated::FeatureId::Export,
                    settings,
                    message,
                )?)
            }
            Message::Model(message) => {
                let Some(outcome) = self.model_card.update(message, file_dialog, settings)? else {
                    return Ok(None);
                };
                Outcome::Model(outcome)
            }
            Message::OnnxChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsexportstateexportonnx(draft, value)
                })?,
            ),
            Message::TensorRtChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsexportstatebuildtensorrt(draft, value)
                })?,
            ),
            Message::OpsetChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsexportstateopsetversion(draft, value)
                })?,
            ),
            Message::SimplifyChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsexportstatesimplify(draft, value)
                })?,
            ),
            Message::Workspace(message) => {
                let Some(schedule) = crate::view::workflow::update_workspace(settings, message)?
                else {
                    return Ok(None);
                };
                Outcome::SettingsEdited(schedule)
            }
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
            Component::default().update(
                &mut crate::view::settings::SettingsModel::default(),
                None,
                Message::Output(crate::view::workflow::output::Message::Browse(id))
            ),
            Ok(Some(Outcome::DialogRequested(value))) if value == id
        ));
    }
}

#[cfg(test)]
mod format_tests {
    use super::*;
    use crate::generated::FeatureId;
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support::{accepted_model_for, bootstrapped};

    #[test]
    fn format_controls_preserve_prepared_weights_and_reject_an_empty_run() {
        let mut settings = installed_settings_model();
        let mut component = Component::default();
        let mut model = bootstrapped();
        let initial = settings.draft.as_ref().unwrap();
        assert!(initial.workflows.exportstate.exportonnx);
        assert!(initial.workflows.exportstate.buildtensorrt);
        model.model_snapshot = Some(accepted_model_for(&model, initial, FeatureId::Export));
        let selected = model.model_snapshot.clone();
        for onnx in [false, true] {
            for engine in [false, true] {
                component
                    .update(&mut settings, None, Message::OnnxChanged(onnx))
                    .unwrap();
                component
                    .update(&mut settings, None, Message::TensorRtChanged(engine))
                    .unwrap();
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
