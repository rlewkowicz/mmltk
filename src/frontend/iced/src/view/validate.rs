use crate::view::shared::status_text;
pub mod results;
pub mod samples;
// CLEANUP-IGNORE: Validate declares the concrete dependencies required by its independent Iced component.
use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::view_model::ApplicationModel;
use iced::widget::{button, column, container, text};

#[derive(Debug, Clone)]
pub enum Message {
    Deployment(crate::view::shared::deployment::Message),
    Gpu(crate::view::workflow::gpu::Message),
    Output(crate::view::workflow::output::Message),
    Loading(crate::view::workflow::loading::Message),
    Lanes(i32),
    StartRequested,
    StopRequested,
    DialogRequested(u64),
    Model(crate::view::workflow::model_card::Message),
    // CLEANUP-IGNORE: Validate retains its generated batch-size message before its workspace child message.
    BatchSizeChanged(u64),
    DisplayConfidenceChanged(f32),
    Samples(samples::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    Sample(samples::Message),
    StartRequested,
    StopRequested,
    // CLEANUP-IGNORE: Validate retains its local dialog outcome and workflow-bound child component ownership.
    DialogRequested(u64),
    // CLEANUP-IGNORE: Validate's local settings outcome precedes its distinct model-card outcomes.
    SettingsEdited(crate::view::settings::EditSchedule),
    Model(crate::view::workflow::model_card::Outcome),
}

pub struct Component {
    model_card: crate::view::workflow::model_card::Component,
    samples: samples::Component,
    pub(crate) input: crate::workspace_input::Binding,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            samples: Default::default(),
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                // CLEANUP-IGNORE: Validate binds the child owner to its generated feature.
                crate::generated::FeatureId::Validate,
            ),
        }
    }
}

impl Component {
    pub fn capture_preview(
        &self,
        snapshot: Option<&crate::generated::ValidationSnapshot>,
        display: crate::generated::ValidationDisplaySettings,
    ) -> crate::generated::ValidationRunPreview {
        self.samples.capture_preview(snapshot, display)
    }
    // CLEANUP-IGNORE: Validate owns this local view entry point.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        let settings_edit_available = settings.draft.is_some()
            && model.workflow_settings_edit_available(crate::generated::FeatureId::Validate);
        let settings_settled = !settings.has_local_edits();
        let draft = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.validate);
        let relevant_dialogs =
            [crate::generated::constraint_workflowsvalidaterequestcompiledpath().stable_field_id];
        let dialogs = model
            .workflow
            .dialogs(crate::generated::FeatureId::Validate)
            .filter(|fact| relevant_dialogs.contains(&fact.stable_field_id))
            .fold(column![].spacing(6), |column, fact| {
                column.push(
                    container(
                        button("Open Dataset")
                            .style(crate::fluent_theme::button_primary)
                            .on_press_maybe(
                                model
                                    .file_dialog_open_available(
                                        fact,
                                        crate::generated::FeatureId::Validate,
                                    )
                                    .then_some(Message::DialogRequested(fact.stable_field_id)),
                            ),
                    )
                    .id(format!("dialog.{}", fact.stable_field_id)),
                )
            });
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
        let setup = column![
            self.model_card
                .view(crate::view::workflow::model_card::State::from_settings(
                    crate::generated::FeatureId::Validate,
                    settings.draft.as_ref(),
                    model.model_snapshot.as_ref(),
                    settings_edit_available,
                    settings_settled
                        && settings.draft.as_ref().is_some_and(|draft| {
                            model.model_selection_available(
                                draft,
                                crate::generated::FeatureId::Validate,
                            )
                        }),
                    model.model_stop_available(),
                ))
                .map(Message::Model),
            crate::view::shared::deployment::view(
                crate::generated::FeatureId::Validate,
                settings,
                settings_edit_available
            )
            .map(Message::Deployment),
            crate::view::shared::identified(
                "validate.card.inputs",
                crate::view::shared::card(
                    "Validation",
                    "",
                    column![
                        status_text(
                            draft
                                .filter(|value| !value.request.compiledpath.is_empty())
                                .map(|value| value.request.compiledpath.as_str())
                                .or_else(|| model
                                    .settings_snapshot
                                    .as_ref()
                                    .map(|value| value.validationsource.as_str()))
                                .filter(|path| !path.is_empty())
                                .unwrap_or("No dataset selected")
                        )
                        .size(12),
                        dialogs,
                        progress,
                    ]
                    .spacing(crate::view::workflow::FIELD_SPACING)
                )
            ),
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Validate,
                model.primary_action_active(crate::generated::FeatureId::Validate),
                settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| {
                        model.compute_start_available(draft, crate::generated::FeatureId::Validate)
                    })
                    .then_some(Message::StartRequested),
                model
                    .compute_stop_available(crate::generated::FeatureId::Validate)
                    .then_some(Message::StopRequested),
            ),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
        let center =
            crate::view::workflow::Composition::new(crate::generated::FeatureId::Validate, width)
                .center_width()
                - 2.0 * crate::view::workflow::CARD_PADDING;
        let half = center / 2.0;
        let paired = surface.and_then(crate::presentation_surface::drawable_validation);
        let headings = iced::widget::row![
            container(text("Metrics")).center_x(iced::Fill).width(half),
            container(text("Validation Preview"))
                .center_x(iced::Fill)
                .width(half),
        ]
        .height(crate::view::aspect_ratio::HEADER_HEIGHT)
        .align_y(iced::Center);
        let atlas = self
            .samples
            .atlas(paired.clone(), settings, self.input.clone())
            .map(Message::Samples);
        let controls = if paired
            .as_ref()
            .is_some_and(|(_, content)| content.metadata.detail)
        {
            crate::view::image_viewer::control_footprint(self.samples.controls(model))
                .map(Message::Samples)
        } else {
            self.samples.controls(model).map(Message::Samples)
        };
        let base = column![
            headings,
            iced::widget::row![
                container(results::view(model)).width(half),
                container(atlas).width(half)
            ]
            .height(center * 9.0 / 16.0),
            iced::widget::row![
                iced::widget::space::horizontal().width(half),
                container(controls).width(half),
            ],
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .width(center);
        let workspace = if let Some((surface, content)) =
            paired.filter(|(_, content)| content.metadata.detail)
        {
            container(iced::widget::stack![
                base,
                self.samples
                    .detail(surface, content, model, settings, self.input.clone())
                    .map(Message::Samples)
            ])
            .clip(true)
            .into()
        } else {
            base.into()
        };
        let advanced = crate::view::shared::card(
            "Advanced",
            "Adjust validation and preview options.",
            column![
                crate::view::workflow::loading::view(
                    crate::generated::FeatureId::Validate,
                    settings,
                    settings_edit_available
                )
                .map(Message::Loading),
                crate::view::workflow::fields::numeric_grid()
                    .push(crate::view::workflow::fields::number_u64(
                        "Batch size",
                        draft.map_or(1, |value| value.request.batchsize),
                        crate::generated::constraint_workflowsvalidaterequestbatchsize(),
                        settings_edit_available,
                        Message::BatchSizeChanged
                    ))
                    .push(crate::view::workflow::fields::effective_batch(
                        crate::generated::FeatureId::Validate,
                        false,
                        model,
                        settings
                    ))
                    .push(crate::view::workflow::fields::number_i32(
                        "Validate lanes",
                        draft.map_or(1, |value| value.request.lanes),
                        crate::generated::constraint_workflowsvalidaterequestlanes(),
                        settings_edit_available,
                        Message::Lanes
                    )),
                crate::view::workflow::fields::decimal_f32(
                    "Display confidence",
                    draft.map_or(0.4, |value| value.display.confidencethreshold),
                    crate::generated::constraint_workflowsvalidatedisplayconfidencethreshold(),
                    settings_edit_available,
                    Message::DisplayConfidenceChanged,
                ),
                text("Preview only").size(12),
                button("Stop").on_press_maybe(
                    model
                        .compute_stop_available(crate::generated::FeatureId::Validate)
                        .then_some(Message::StopRequested),
                ),
            ]
            .spacing(crate::view::workflow::FIELD_SPACING),
        );
        let output_card = crate::view::workflow::output::view(
            crate::generated::FeatureId::Validate,
            model,
            settings,
            model
                .workflow
                .validation
                .as_ref()
                .map(|snapshot| &snapshot.operation.output),
        )
        .map(Message::Output);
        crate::view::workflow::Regions::new(
            // CLEANUP-IGNORE: Validate supplies its generated page identity to the shared compositor.
            crate::generated::FeatureId::Validate,
            // CLEANUP-IGNORE: Validate supplies local regions through the shared workflow compositor.
            setup,
            workspace,
            advanced,
            None,
        )
        .with_run_cards(model, settings, output_card, Message::Gpu)
        .render(width)
    }

    // CLEANUP-OFF: Page-local message dispatch uses distinct types and feature identity; GPU editing already belongs to the shared gpu component.
    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        file_dialog: Option<&crate::generated::FileDialogSnapshot>,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                crate::generated::FeatureId::Validate,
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
                    crate::generated::FeatureId::Validate,
                    value,
                )?)
            }
            Message::Lanes(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsvalidaterequestlanes(draft, value)
                })?,
            ),
            Message::Loading(message) => {
                Outcome::SettingsEdited(crate::view::workflow::loading::update(
                    crate::generated::FeatureId::Validate,
                    settings,
                    message,
                )?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::StopRequested => Outcome::StopRequested,
            // CLEANUP-IGNORE: Validate maps its dialog identity before the distinct model-card child outcome.
            Message::DialogRequested(id) => Outcome::DialogRequested(id),
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => {
                Outcome::SettingsEdited(crate::view::shared::deployment::update(
                    crate::generated::FeatureId::Validate,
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
            Message::BatchSizeChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    // CLEANUP-IGNORE: Validate applies its generated batch-size edit before workspace routing.
                    crate::generated::edit_workflowsvalidaterequestbatchsize(draft, value)
                })?,
                // CLEANUP-IGNORE: Validate closes its local settings outcome before workspace routing.
            ),
            Message::DisplayConfidenceChanged(value) => Outcome::SettingsEdited(settings.edit(
                crate::view::settings::EditCadence::Debounced,
                |draft| {
                    crate::generated::edit_workflowsvalidatedisplayconfidencethreshold(draft, value)
                },
            )?),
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
        let model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(model.settings_snapshot.as_ref().unwrap());
        let mut component = Component::default();
        let mut previous = None;
        for value in [0.0, 1.0, 0.437] {
            let Some(Outcome::SettingsEdited(crate::view::settings::EditSchedule::Debounce(
                generation,
            ))) = component
                .update(
                    &mut settings,
                    None,
                    Message::DisplayConfidenceChanged(value),
                )
                .unwrap()
            else {
                panic!("shared debounce");
            };
            if let Some(stale) = previous {
                assert!(!settings.debounce_elapsed(stale));
            }
            assert!(settings.debounce_elapsed(generation));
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
                    .update(&mut settings, None, Message::Samples(message))
                    .unwrap()
                    .is_none()
            );
        }
        let identity = crate::generated::ValidationSampleIdentity {
            generation: 7,
            datasetindex: 42,
        };
        assert!(
            matches!(component.update(&mut settings, None, Message::Samples(samples::Message::Select(identity.clone()))).unwrap(),
            Some(Outcome::Sample(samples::Message::Select(actual))) if actual == identity)
        );
    }

    #[test]
    fn validation_start_is_a_domain_outcome() {
        assert!(matches!(
            Component::default().update(
                &mut crate::view::settings::SettingsModel::default(),
                None,
                Message::StartRequested
            ),
            Ok(Some(Outcome::StartRequested))
        ));
    }
}
